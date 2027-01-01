/*
 * transfer - copies, moves and deletes done by transferk, from the shell
 * (TR4 step 5; docs/TRANSFERS.md sections 5 and 14).
 *
 *   transfer copy [--wait] [--verify] [--conflicts=RULE] FROM... FOLDER
 *   transfer move [--wait] [--conflicts=RULE] FROM... FOLDER
 *   transfer delete [--wait] [--trash] PATH...
 *   transfer list
 *   transfer show [--files] ID
 *   transfer pause|resume|cancel ID
 *   transfer allow|deny ID
 *   transfer cancel --remove ID
 *   transfer undo [--wait] ID
 *   transfer sums ID
 *   transfer check [--wait] LIST [FOLDER]
 *
 * The work is transferk's, the same engine and queue Files and the
 * desktop use: a copy survives a power cut and is picked up again at the
 * next login, every file that fails is set aside with its reason while
 * the rest goes on, and the job shows in the Transfers window, where the
 * person can pause, stop or decide it. Without --wait the command hands
 * the job over and returns at once ("Queued job 12"); with --wait it
 * follows it to its end and says what happened, and Ctrl+C cancels it.
 *
 * `cp` and `mv` stay the plain commands that copy by themselves (they
 * also work where there is no desktop, in the rescue console); this one
 * needs the person's session, since transferk is a session service.
 *
 * AGENTS (TR6; docs/TRANSFERS.md section 16). Run by an agent (`agents
 * start NAME -- transfer copy ...`), a job is asked for: transferk checks
 * it against the agent's folder grants, and it waits ("asking") for the
 * person's `transfer allow ID` (or Allow in the Transfers window) or
 * `transfer deny ID`. An agent can't allow; it may pause, resume and
 * cancel its own jobs.
 *
 * --json gives every job, file and reason as data (docs/AI.md 3.1:
 * honest machine-readable state). A name that is taken follows
 * --conflicts (ask, keep-both, replace-older, replace, skip), or else the
 * person's setting (Settings > Storage, "When a name is taken"): "Ask me"
 * sets the file aside for the person to decide in Transfers, "Rename"
 * gives it a free name ("x (2)"). Nothing is replaced unless asked for.
 *
 * Permission is transferk's and the kernel's: the command has no power
 * of its own, and a refusal comes back with the rule that decided.
 * --service=NAME talks to a transferk published under NAME (transferk
 * --test-port) instead of the session's, and --trash-at=DIR names that
 * transferk's Trash (its --trash): for tests.
 *
 * A delete of things in the Trash's files folder is an erase from the
 * Trash (TJ_TRASH, as Files does), so their notes of where they came from
 * go too (TR4 review).
 *
 * UNDO (TR5; docs/TRANSFERS.md section 15). `transfer undo ID` asks
 * transferk to undo an ended job: what a copy made goes, a move goes back,
 * a Move to Trash is restored. A file that changed since the job is left
 * as it is and listed (the owner's answer), never overwritten or
 * deleted; with --wait the command follows the undo to its end, lists
 * what it left and exits 1 if it left anything. Ctrl+C then only stops
 * following: an undo cut in half can't be undone again, so it goes on.
 * `transfer cancel --remove ID` cancels a job and then undoes it.
 * `transfer sums ID` prints an ended job's checksums as a b2sum list
 * (user/transfer/sumlist.h): `transfer sums 12 > list` and, in the job's
 * destination folder, `b2sum -c list` checks the copies anywhere.
 *
 * CHECK (TR5 step 4). `transfer check LIST [FOLDER]` reads every file a
 * b2sum list names (FOLDER: the folder the names are relative to, the
 * list's own folder if not given) from the disk and compares it with the
 * list: a job like any other (progress, pause, the Transfers window),
 * which changes nothing. With --wait the command lists the files that
 * differ or are missing and exits 1 if there are any.
 */
#include "command.h"
#include "fileops/fileops.h"
#include "lib/errno.h"
#include "system_prefs.h"
#include "transfer/batch.h"
#include "transfer/client.h"
#include "transfer/policy.h"
#include "transfer/sumlist.h"
#include "lib/blake2b.h"

static struct command c = {
    .name = "transfer",
    .group = HELP_GROUP_FILES,
    .usage = "transfer copy [--wait] [--verify] [--conflicts=RULE] FROM... FOLDER\n"
             "       transfer move [--wait] [--conflicts=RULE] FROM... FOLDER\n"
             "       transfer delete [--wait] [--trash] PATH...\n"
             "       transfer list\n"
             "       transfer show [--files] ID\n"
             "       transfer pause|resume|cancel ID\n"
             "       transfer allow|deny ID\n"
             "       transfer cancel --remove ID\n"
             "       transfer undo [--wait] ID\n"
             "       transfer sums ID\n"
             "       transfer check [--wait] LIST [FOLDER]",
    .about = "Copies, moves and deletes through the transfer service (transferk): the\n"
             "same queue as Files and the Transfers window. A file that fails is set\n"
             "aside with its reason and the rest goes on; a copy survives a power cut.\n"
             "  --wait          follow the job to its end (Ctrl+C cancels it); without\n"
             "                  it the job is queued and the command returns\n"
             "  --verify        read each copy back and compare (moves always do)\n"
             "  --conflicts=R   a name that is taken: ask (set aside for you, in\n"
             "                  Transfers), keep-both (\"x (2)\"), replace-older,\n"
             "                  replace, skip. Default: your setting (Settings >\n"
             "                  Storage, \"When a name is taken\")\n"
             "  --trash         delete: into the Trash instead of for good\n"
             "  --files         show: every file of the job, not only those waiting\n"
             "  --remove        cancel: then undo what the job made\n"
             "undo takes an ended job back (a changed file is left as it is, and\n"
             "listed); sums prints its checksums as a b2sum list (b2sum -c checks it);\n"
             "check reads a folder's files against such a list (FOLDER: the list's own\n"
             "folder if not given) and lists those that differ or are missing.\n"
             "A job an agent asks for waits (\"asking\") until you allow or deny it.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

/* The options, as typed. */
static struct {
    bool wait, verify, trash, files, remove;
    int  conflicts;                     /* enum tj_conflict, -1: the setting */
    const char *service;                /* --service=NAME, NULL: the session's */
    const char *trash_at;               /* --trash-at=DIR (tests), NULL: home's */
} opt = { .conflicts = -1 };

static volatile bool interrupted;

static void on_interrupt(int signal, struct signal_info *info, struct signal_context *context)
{
    (void)signal;
    (void)info;
    (void)context;
    interrupted = true;
}

/* ------------------------------------------------------------- words -- */

static const char *const conflict_words[] = {
    [TJ_ASK] = "ask", [TJ_KEEP_BOTH] = "keep-both", [TJ_REPLACE_OLDER] = "replace-older",
    [TJ_REPLACE] = "replace", [TJ_SKIP] = "skip",
};
#define CONFLICT_WORDS (sizeof conflict_words / sizeof conflict_words[0])

static const char *conflict_word(unsigned rule)
{
    return rule < CONFLICT_WORDS && conflict_words[rule] != NULL ? conflict_words[rule] : "?";
}

static const char *state_word(unsigned state)
{
    switch (state) {
    case TX_QUEUED:    return "queued";
    case TX_RUNNING:   return "running";
    case TX_PAUSED:    return "paused";
    case TX_WAITING:   return "waiting";
    case TX_FINISHED:  return "finished";
    case TX_CANCELLED: return "cancelled";
    case TX_FAILED:    return "failed";
    case TX_ASKING:    return "asking";
    default:           return "?";
    }
}

/* What a job does, by its op and flags (a Move to Trash is a move). */
static const char *op_word(unsigned op, uint32_t flags)
{
    if (op == TJ_MOVE && (flags & TJ_TRASH))
        return "trash";
    if (op == TJ_MOVE && (flags & TJ_RESTORE))
        return "restore";
    if (op == TJ_DELETE && (flags & TJ_TRASH))
        return "empty-trash";
    switch (op) {
    case TJ_COPY:   return "copy";
    case TJ_MOVE:   return "move";
    case TJ_DELETE: return "delete";
    case TJ_CHECK:  return "check";
    default:        return "?";
    }
}

static const char *reason_word(unsigned reason)
{
    switch (reason) {
    case TJ_REASON_NONE:      return "none";
    case TJ_REASON_CONFLICT:  return "conflict";
    case TJ_REASON_ERROR:     return "error";
    case TJ_REASON_RETRIES:   return "retries";
    case TJ_REASON_TOO_BIG:   return "too-big";
    case TJ_REASON_GONE:      return "gone";
    case TJ_REASON_SAME_NAME: return "same-name";
    case TJ_REASON_BAD_NAME:  return "bad-name";
    case TJ_REASON_UNREAD:    return "unread";
    case TJ_REASON_STOPPED:   return "stopped";
    case TJ_REASON_CHANGED:   return "changed";
    case TJ_REASON_NOT_EMPTY: return "not-empty";
    case TJ_REASON_DIFFERS:   return "differs";
    default:                  return "?";
    }
}

static const char *kind_word(unsigned kind)
{
    return kind == TJ_DIR ? "folder" : kind == TJ_LINK ? "link" : "file";
}

static const char *file_state_word(unsigned state)
{
    return state == TJ_DONE ? "done" : state == TJ_ASIDE ? "aside" : "to-do";
}

static const char *const done_words[] = {
    "created", "replaced", "skipped", "merged", "moved", "found", "deleted", "by-you",
};

/* Strictly a job id: digits only, not 0. */
static bool parse_id(const char *word, uint64_t *out)
{
    uint64_t n = 0;
    if (word == NULL || *word == '\0')
        return false;
    for (const char *p = word; *p != '\0'; p++) {
        if (*p < '0' || *p > '9' || n > (UINT64_MAX - 9) / 10)
            return false;
        n = n * 10 + (uint64_t)(*p - '0');
    }
    *out = n;
    return n != 0;
}

/* A refusal from transferk, said with its rule's words. */
static void refused(const char *what, int err, const struct tx_reply *r)
{
    command_error(&c, err, "%s: %s", what, r != NULL && r->text[0] != '\0' ? r->text
                                                                         : error_name(err));
}

/* ------------------------------------------------------- the service -- */

static int connect(struct tc_client *client)
{
    *client = (struct tc_client){ .service = -1, .port = -1 };
    int err = opt.service != NULL ? tc_connect_name(client, opt.service) : tc_connect(client);
    if (err == -EAGAIN) {
        /* transferk is starting (at login): a moment more. */
        uint64_t until = uptime_ms() + 3000;
        while (err == -EAGAIN && uptime_ms() < until) {
            sleep_ms(50);
            err = opt.service != NULL ? tc_connect_name(client, opt.service)
                                      : tc_connect(client);
        }
    }
    if (err == -EPERM)
        command_error(&c, err, "the transfer service here is another account's");
    else if (err < 0)
        command_error(&c, err, "the transfer service (transferk) can't be reached: %s%s",
                      error_name(err), opt.service == NULL
                                       ? " (it runs in a desktop session; cp and mv work "
                                         "without it)" : "");
    return err;
}

/* ------------------------------------------------------- job records -- */

static void json_record(const char *key, const struct tx_job_record *r)
{
    json_object(&c, key);
    json_uint(&c, "job", r->job);
    json_string(&c, "op", op_word(r->op, r->flags));
    json_string(&c, "state", state_word(r->state));
    if (r->op != TJ_DELETE)
        json_string(&c, "conflicts", conflict_word(r->conflict));
    json_bool(&c, "verify", (r->flags & TJ_VERIFY) != 0);
    json_string(&c, "title", r->title);
    json_string(&c, "dest", r->dest);
    json_uint(&c, "items_total", r->items_total);
    json_uint(&c, "items_done", r->items_done);
    json_uint(&c, "items_waiting", r->items_aside);
    json_uint(&c, "bytes_total", r->bytes_total);
    json_uint(&c, "bytes_done", r->bytes_done);
    json_uint(&c, "bytes_per_s", r->bytes_per_s);
    json_uint(&c, "warnings", r->warnings);
    json_uint(&c, "agent", r->agent);
    json_string(&c, "why", r->text);
    json_bool(&c, "undoable", (r->history & TX_HISTORY_UNDOABLE) != 0);
    json_uint(&c, "undone_by", r->undone_by);   /* 0: not undone       */
    json_uint(&c, "undoes", r->undoes);         /* 0: not an undo      */
    json_bool(&c, "remove_after_cancel", (r->history & TX_HISTORY_REMOVE) != 0);
    json_uint(&c, "items_left", r->items_left);
    json_end_object(&c);
}

/* "45% (12 of 30 items, 2.1 MiB of 4.7 MiB)" */
static void progress_text(uint64_t bytes_done, uint64_t bytes_total, uint32_t done,
                          uint32_t total, char *out, size_t size)
{
    unsigned percent = bytes_total > 0 ? (unsigned)(bytes_done * 100 / bytes_total)
                       : total > 0     ? (unsigned)((uint64_t)done * 100 / total) : 0;
    if (percent > 100)
        percent = 100;
    char a[24], b[24];
    command_size_text(bytes_done, a, sizeof a);
    command_size_text(bytes_total, b, sizeof b);
    snprintf(out, size, "%u%% (%u of %u items, %s of %s)", percent, done, total, a, b);
}

/* The jobs, from transferk; *records malloc'd. */
static int fetch_jobs(struct tc_client *client, struct tx_job_record **records,
                      uint32_t *count)
{
    struct tx_reply r;
    int err = tc_list(client, records, count, &r);
    if (err < 0)
        refused("can't list the jobs", err, &r);
    return err;
}

static void do_list(struct tc_client *client)
{
    struct tx_job_record *recs = NULL;
    uint32_t n = 0;
    if (fetch_jobs(client, &recs, &n) < 0)
        return;
    if (c.json) {
        json_array(&c, "jobs");
        for (uint32_t i = 0; i < n; i++)
            json_record(NULL, &recs[i]);
        json_end_array(&c);
    } else if (n == 0) {
        command_print(&c, "No transfers.\n");
    } else {
        command_print(&c, "%6s  %-9s  %-6s  %-40s  %s\n", "JOB", "STATE", "WHAT", "ITEMS",
                      "DONE");
        for (uint32_t i = 0; i < n; i++) {
            const struct tx_job_record *r = &recs[i];
            char what[TX_NAME_MAX + TJ_PATH_MAX + 8], done[96];
            if (r->dest[0] != '\0' && r->op != TJ_DELETE)
                snprintf(what, sizeof what, "%s -> %s", r->title, r->dest);
            else
                snprintf(what, sizeof what, "%s", r->title);
            progress_text(r->bytes_done, r->bytes_total, r->items_done, r->items_total, done,
                          sizeof done);
            command_print(&c, "%6llu  %-9s  %-6s  %-40s  %s", (unsigned long long)r->job,
                          state_word(r->state), op_word(r->op, r->flags), what, done);
            if (r->items_aside > 0)
                command_print(&c, ", %u wait for you", r->items_aside);
            if (r->text[0] != '\0')
                command_print(&c, " - %s", r->text);
            if (r->undoes != 0)
                command_print(&c, " (undoes job %llu)", (unsigned long long)r->undoes);
            if (r->undone_by != 0)
                command_print(&c, " (undone by job %llu)", (unsigned long long)r->undone_by);
            command_print(&c, "\n");
        }
    }
    free(recs);
}

/* Every waiting file of `job` (tc_items: each with its source path). */
static void show_waiting(struct tc_client *client, uint64_t job)
{
    uint32_t from = 0;
    bool first = true;
    if (c.json)
        json_array(&c, "waiting");
    do {
        struct tx_item_record *items = NULL;
        uint32_t count = 0, next = 0;
        struct tx_reply r;
        int err = tc_items(client, job, from, &items, &count, &next, &r);
        if (err < 0) {
            refused("can't read the files that wait", err, &r);
            break;
        }
        for (uint32_t i = 0; i < count; i++) {
            char why[160];
            tp_reason_text(items[i].reason, items[i].error, error_name, why, sizeof why);
            if (c.json) {
                json_object(&c, NULL);
                json_uint(&c, "item", items[i].item);
                json_string(&c, "path", items[i].path);
                json_string(&c, "kind", kind_word(items[i].kind));
                json_string(&c, "reason", reason_word(items[i].reason));
                json_int(&c, "errno", items[i].error);
                json_string(&c, "why", why);
                json_uint(&c, "size", items[i].size);
                json_end_object(&c);
            } else {
                if (first)
                    command_print(&c, "Waiting for you (decide in Transfers):\n");
                first = false;
                command_print(&c, "  %s - %s\n", items[i].path, why);
            }
        }
        free(items);
        from = next;
    } while (from != 0);
    if (c.json)
        json_end_array(&c);
}

/* A file's path within the job, from its folders (parents come first in
 * transferk's list; `at` maps an item to its record, or is NULL when the
 * job is too big for the map: then just the name). */
static void file_path(const struct tx_file_record *recs, const uint32_t *at, uint32_t at_size,
                      const struct tx_file_record *f, char *out, size_t size)
{
    char tmp[TJ_PATH_MAX];
    snprintf(out, size, "%s", f->name);
    unsigned depth = 0;
    for (uint32_t p = f->parent; at != NULL && p != TJ_NONE && p < at_size &&
                                 at[p] != UINT32_MAX && depth < 64; depth++) {
        const struct tx_file_record *up = &recs[at[p]];
        snprintf(tmp, sizeof tmp, "%s/%s", up->name, out);
        snprintf(out, size, "%s", tmp);
        p = up->parent;
    }
}

#define FILES_MAP_MAX (1u << 20)        /* items mapped for paths           */

static void show_files(struct tc_client *client, uint64_t job)
{
    struct tx_file_record *all = NULL;
    uint32_t n = 0, cap = 0, from = 0, max_item = 0;
    do {
        struct tx_files_head head;
        struct tx_file_record *recs = NULL;
        uint32_t next = 0;
        struct tx_reply r;
        int err = tc_files(client, job, from, TX_FILTER_ALL, &head, &recs, &next, &r);
        if (err < 0) {
            refused("can't read the job's files", err, &r);
            break;
        }
        if (n + head.count > cap) {
            uint32_t want = cap == 0 ? 256 : cap;
            while (want < n + head.count)
                want *= 2;
            struct tx_file_record *grown = realloc(all, (size_t)want * sizeof *all);
            if (grown == NULL) {
                free(recs);
                command_error(&c, -ENOMEM, "not enough memory for the job's files");
                break;
            }
            all = grown;
            cap = want;
        }
        for (uint32_t i = 0; i < head.count; i++) {
            all[n++] = recs[i];
            if (recs[i].item > max_item)
                max_item = recs[i].item;
        }
        free(recs);
        from = next;
    } while (from != 0);

    uint32_t *at = NULL, at_size = 0;
    if (n > 0 && max_item < FILES_MAP_MAX) {
        at_size = max_item + 1;
        at = malloc((size_t)at_size * sizeof *at);
        if (at != NULL) {
            memset(at, 0xff, (size_t)at_size * sizeof *at);
            for (uint32_t i = 0; i < n; i++)
                at[all[i].item] = i;
        }
    }
    if (c.json)
        json_array(&c, "files");
    else if (n > 0)
        command_print(&c, "Files:\n");
    for (uint32_t i = 0; i < n; i++) {
        const struct tx_file_record *f = &all[i];
        char path[TJ_PATH_MAX], why[160] = "";
        file_path(all, at, at_size, f, path, sizeof path);
        if (f->state == TJ_ASIDE)
            tp_reason_text(f->reason, f->error, error_name, why, sizeof why);
        if (c.json) {
            json_object(&c, NULL);
            json_uint(&c, "item", f->item);
            json_string(&c, "path", path);
            json_string(&c, "kind", kind_word(f->kind));
            json_string(&c, "state", file_state_word(f->state));
            json_array(&c, "done");
            for (unsigned b = 0; b < sizeof done_words / sizeof done_words[0]; b++)
                if (f->done & (1u << b))
                    json_string(&c, NULL, done_words[b]);
            json_end_array(&c);
            if (f->state == TJ_ASIDE) {
                json_string(&c, "reason", reason_word(f->reason));
                json_string(&c, "why", why);
            }
            json_int(&c, "errno", f->error);
            json_uint(&c, "size", f->size);
            json_end_object(&c);
        } else {
            char how[64] = "";
            size_t used = 0;
            for (unsigned b = 0; b < sizeof done_words / sizeof done_words[0]; b++)
                if (f->done & (1u << b) && used + 12 < sizeof how)
                    used += (size_t)snprintf(how + used, sizeof how - used, "%s%s",
                                             used ? ", " : " (", done_words[b]);
            if (used > 0)
                snprintf(how + used, sizeof how - used, ")");
            command_print(&c, "  %-6s %s%s%s%s%s\n", file_state_word(f->state), path,
                          f->kind == TJ_DIR ? "/" : "", how, why[0] ? " - " : "", why);
        }
    }
    if (c.json)
        json_end_array(&c);
    free(at);
    free(all);
}

/* What an ended undo left as it was (TX_LEFT), each with where it is and
 * why: the person decides what to do with them. How many it listed. */
/* An ended undo's items left as they were, or a check's files not as its
 * list says (`title` before the first). */
static uint32_t show_left(struct tc_client *client, uint64_t job, const char *title)
{
    uint32_t from = 0, shown = 0;
    if (c.json)
        json_array(&c, "left");
    do {
        struct tx_item_record *items = NULL;
        uint32_t count = 0, next = 0;
        struct tx_reply r;
        int err = tc_left(client, job, from, &items, &count, &next, &r);
        if (err < 0) {
            refused("can't read the files left", err, &r);
            break;
        }
        for (uint32_t i = 0; i < count; i++) {
            char why[160];
            tp_reason_text(items[i].reason, items[i].error, error_name, why, sizeof why);
            if (c.json) {
                json_object(&c, NULL);
                json_uint(&c, "item", items[i].item);
                json_string(&c, "path", items[i].path);
                json_string(&c, "kind", kind_word(items[i].kind));
                json_string(&c, "reason", reason_word(items[i].reason));
                json_int(&c, "errno", items[i].error);
                json_string(&c, "why", why);
                json_end_object(&c);
            } else {
                if (shown == 0)
                    command_print(&c, "%s:\n", title);
                command_print(&c, "  %s%s - %s\n", items[i].path,
                              items[i].kind == TJ_DIR ? "/" : "", why);
            }
            shown++;
        }
        free(items);
        from = next;
    } while (from != 0);
    if (c.json)
        json_end_array(&c);
    return shown;
}

static bool ended_state(unsigned state)
{
    return state == TX_FINISHED || state == TX_CANCELLED || state == TX_FAILED;
}

static void do_show(struct tc_client *client, uint64_t job)
{
    struct tx_job_record *recs = NULL;
    uint32_t n = 0;
    if (fetch_jobs(client, &recs, &n) < 0)
        return;
    const struct tx_job_record *r = NULL;
    for (uint32_t i = 0; i < n && r == NULL; i++)
        if (recs[i].job == job)
            r = &recs[i];
    if (r == NULL) {
        command_error(&c, -ENOENT, "there is no job %llu (transfer list shows them)",
                      (unsigned long long)job);
        free(recs);
        return;
    }
    if (c.json) {
        json_record("job", r);
    } else {
        char done[96], speed[24];
        progress_text(r->bytes_done, r->bytes_total, r->items_done, r->items_total, done,
                      sizeof done);
        command_print(&c, "Job %llu: %s %s", (unsigned long long)r->job,
                      op_word(r->op, r->flags), r->title);
        if (r->dest[0] != '\0' && r->op != TJ_DELETE)
            command_print(&c, r->op == TJ_CHECK ? " against %s" : " to %s", r->dest);
        command_print(&c, "\n  State: %s, %s", state_word(r->state), done);
        if (r->state == TX_RUNNING && r->bytes_per_s > 0) {
            command_size_text(r->bytes_per_s, speed, sizeof speed);
            command_print(&c, ", %s/s", speed);
        }
        command_print(&c, "\n");
        if (r->text[0] != '\0')
            command_print(&c, "  Why: %s\n", r->text);
        if (r->op != TJ_DELETE && r->op != TJ_CHECK)
            command_print(&c, "  When a name is taken: %s%s\n", conflict_word(r->conflict),
                          r->flags & TJ_VERIFY ? "; copies are read back" : "");
        if (r->items_aside > 0)
            command_print(&c, "  Waiting for you: %u\n", r->items_aside);
        if (r->agent != 0)
            command_print(&c, "  Asked by agent %u\n", r->agent);
        if (r->undoes != 0)
            command_print(&c, "  Undoes job %llu\n", (unsigned long long)r->undoes);
        if (r->undone_by != 0)
            command_print(&c, "  Undone by job %llu\n", (unsigned long long)r->undone_by);
        else if (r->history & TX_HISTORY_UNDOABLE)
            command_print(&c, "  Can be undone: transfer undo %llu\n",
                          (unsigned long long)r->job);
        if (r->history & TX_HISTORY_REMOVE)
            command_print(&c, "  Cancelling; then what it made is removed\n");
    }
    bool waiting = r->items_aside > 0;
    bool left = (r->undoes != 0 || r->op == TJ_CHECK) && ended_state(r->state) &&
                r->items_left > 0;
    bool check = r->op == TJ_CHECK;
    free(recs);
    if (opt.files)
        show_files(client, job);
    else if (waiting || c.json)
        show_waiting(client, job);
    if (left)
        show_left(client, job, check ? "Not as the list says" : "Left as they were");
}

static void do_control(struct tc_client *client, const char *action, uint64_t job)
{
    uint16_t type = strcmp(action, "pause") == 0    ? TX_PAUSE
                    : strcmp(action, "resume") == 0 ? TX_RESUME
                    : strcmp(action, "allow") == 0  ? TX_ALLOW
                    : strcmp(action, "deny") == 0   ? TX_DENY
                    : opt.remove                    ? TX_CANCEL_REMOVE
                                                    : TX_CANCEL;
    const char *done = type == TX_PAUSE ? "Paused" : type == TX_RESUME ? "Resumed"
                       : type == TX_ALLOW ? "Allowed" : type == TX_DENY ? "Denied" : "Cancelled";
    if (c.preview) {
        command_would(&c, "Would %s job %llu%s.", action, (unsigned long long)job,
                      opt.remove ? " and then undo what it made" : "");
        return;
    }
    struct tx_reply r;
    int err = tc_control(client, type, job, &r);
    if (err < 0) {
        char what[48];
        snprintf(what, sizeof what, "can't %s job %llu", action, (unsigned long long)job);
        refused(what, err, &r);
        return;
    }
    if (c.json) {
        json_uint(&c, "job", job);
        json_string(&c, "result", opt.remove ? "cancel-and-remove" : action);
        if (type == TX_CANCEL_REMOVE && r.count > 0)
            json_uint(&c, "undo", r.job);       /* it had ended: undone now */
    } else if (type == TX_CANCEL_REMOVE && r.count > 0) {
        command_print(&c, "Job %llu had ended: undoing it (job %llu).\n",
                      (unsigned long long)job, (unsigned long long)r.job);
    } else if (type == TX_CANCEL_REMOVE) {
        command_print(&c, "Cancelling job %llu; then what it made is removed "
                          "(transfer list shows the undo).\n", (unsigned long long)job);
    } else {
        command_print(&c, "%s job %llu.\n", done, (unsigned long long)job);
    }
}

/* ------------------------------------------------------ undo and sums -- */

/* Follow an undo to its end: the jobs that undo `job` and, after an undo
 * of a copy, the one that puts the replaced files back (it undoes the
 * undo). Ctrl+C stops following, not the undo. True if it ended. */
#define FOLLOW_MAX 64
static bool follow_undo(struct tc_client *client, uint64_t job, uint64_t *ids, uint32_t *n)
{
    struct tx_reply r;
    if (tc_watch(client, true, &r) < 0)
        r.count = 0;                    /* (no events: it reads every second) */
    ids[0] = job;
    *n = 1;
    for (;;) {
        struct tx_job_record *recs = NULL;
        uint32_t count = 0;
        if (fetch_jobs(client, &recs, &count) < 0)
            return false;
        bool open = false;
        /* (an undo of an undo appears after it: a few rounds over the
         * list take in the whole chain) */
        for (int round = 0; round < 3; round++)
            for (uint32_t i = 0; i < count; i++)
                for (uint32_t k = 0; k < *n && *n < FOLLOW_MAX; k++)
                    if (recs[i].undoes == ids[k] && recs[i].job != ids[k]) {
                        bool known = false;
                        for (uint32_t m = 0; m < *n; m++)
                            known |= ids[m] == recs[i].job;
                        if (!known)
                            ids[(*n)++] = recs[i].job;
                        break;
                    }
        for (uint32_t i = 0; i < count; i++)
            for (uint32_t k = 1; k < *n; k++)
                if (recs[i].job == ids[k] && !ended_state(recs[i].state) &&
                    recs[i].state != TX_WAITING)
                    open = true;
        free(recs);
        if (!open && *n > 1)
            return true;
        if (interrupted) {
            command_error(&c, 0, "stopped following; the undo goes on (transfer list shows it)");
            return false;
        }
        int err = tc_wait(client, 1000);
        if (err < 0 && err != -ETIMEDOUT && err != -EINTR)
            return false;
    }
}

static void do_undo(struct tc_client *client, uint64_t job)
{
    if (c.preview) {
        command_would(&c, "Would undo job %llu.", (unsigned long long)job);
        return;
    }
    struct tx_reply r;
    int err = tc_control(client, TX_UNDO, job, &r);
    if (err < 0) {
        char what[48];
        snprintf(what, sizeof what, "can't undo job %llu", (unsigned long long)job);
        refused(what, err, &r);
        return;
    }
    if (!opt.wait) {
        if (c.json) {
            json_uint(&c, "job", job);
            json_uint(&c, "undo", r.job);
            json_uint(&c, "undo_jobs", r.count);
        } else {
            command_print(&c, "Undoing job %llu (job %llu%s); transfer show %llu says what it "
                              "left.\n", (unsigned long long)job, (unsigned long long)r.job,
                          r.count > 1 ? " and more" : "", (unsigned long long)r.job);
        }
        return;
    }
    if (signal_handle(SIGINT, on_interrupt, 0) < 0)
        command_error(&c, 0, "Ctrl+C can't be caught: it stops the command");
    uint64_t ids[FOLLOW_MAX];
    uint32_t n = 0;
    bool ended = follow_undo(client, job, ids, &n);
    struct tx_job_record *recs = NULL;
    uint32_t count = 0;
    if (fetch_jobs(client, &recs, &count) < 0)
        return;
    uint32_t left = 0;
    if (c.json) {
        json_uint(&c, "job", job);
        json_bool(&c, "ended", ended);
        json_array(&c, "undo_jobs");
    }
    for (uint32_t k = 1; k < n; k++)
        for (uint32_t i = 0; i < count; i++) {
            const struct tx_job_record *u = &recs[i];
            if (u->job != ids[k])
                continue;
            if (c.json) {
                json_object(&c, NULL);
                json_uint(&c, "job", u->job);
                json_uint(&c, "undoes", u->undoes);
                json_string(&c, "op", op_word(u->op, u->flags));
                json_string(&c, "state", state_word(u->state));
                json_uint(&c, "items_done", u->items_done);
                json_uint(&c, "items_left", u->items_left);
                json_uint(&c, "items_waiting", u->items_aside);
            } else if (u->undoes == job) {
                command_print(&c, "Job %llu undid job %llu: %s, %u of %u items.\n",
                              (unsigned long long)u->job, (unsigned long long)job,
                              state_word(u->state), u->items_done, u->items_total);
            } else {
                command_print(&c, "Job %llu put back what job %llu had replaced: %s, %u of %u "
                                  "items.\n", (unsigned long long)u->job,
                              (unsigned long long)job, state_word(u->state), u->items_done,
                              u->items_total);
            }
            if (ended_state(u->state) && u->items_left > 0)
                left += show_left(client, u->job, "Left as they were");
            if (u->state == TX_WAITING && !c.json)
                command_print(&c, "  %u wait for you in Transfers.\n", u->items_aside);
            if (c.json)
                json_end_object(&c);
        }
    if (c.json)
        json_end_array(&c);
    free(recs);
    if (left > 0)
        command_error(&c, 0, "%u item%s left as %s: not everything was undone", left,
                      left == 1 ? "" : "s", left == 1 ? "it was" : "they were");
}

/* A check of FOLDER against the b2sum list LIST (TR5 step 4). */
static void do_check(struct tc_client *client, const char *list_word, const char *folder_word)
{
    char list[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    if (command_path(&c, list_word, list) < 0)
        return;
    if (folder_word != NULL) {
        if (command_path(&c, folder_word, folder) < 0)
            return;
    } else {
        /* The names in a list are relative to where it was made: by
         * default, the folder it is in. */
        size_t cut = strlen(list);
        while (cut > 0 && list[cut - 1] != '/')
            cut--;
        if (cut <= 1) {
            folder[0] = '/';
            folder[1] = '\0';
        } else {
            memcpy(folder, list, cut - 1);
            folder[cut - 1] = '\0';
        }
    }
    struct file_info info;
    int err = file_stat(list, &info);
    if (err < 0) {
        command_fail(&c, "read", list, err);
        return;
    }
    if (info.type != FILE_TYPE_FILE) {
        command_error(&c, -EINVAL, "%s is not a file: check needs a b2sum list", list);
        return;
    }
    err = file_stat(folder, &info);
    if (err < 0) {
        command_fail(&c, "check", folder, err);
        return;
    }
    if (info.type != FILE_TYPE_DIR || strcmp(folder, "/") == 0) {
        command_error(&c, -ENOTDIR, "%s: check needs a folder (not \"/\")", folder);
        return;
    }
    if (c.preview) {
        command_would(&c, "Would check %s against %s.", folder, list);
        return;
    }
    const char *src[] = { folder };
    uint64_t job = 0;
    struct tx_reply r;
    err = tc_job_new(client, TJ_CHECK, TJ_ASK, 0, list, src, 1, &job, &r);
    if (err < 0) {
        refused("can't start the check", err, &r);
        return;
    }
    if (!opt.wait) {
        if (c.json)
            json_uint(&c, "job", job);
        else
            command_print(&c, "Checking %s against %s (job %llu); transfer show %llu says what "
                              "differs.\n", folder, list, (unsigned long long)job,
                          (unsigned long long)job);
        return;
    }
    if (signal_handle(SIGINT, on_interrupt, 0) < 0)
        command_error(&c, 0, "Ctrl+C can't be caught: it stops the command");
    if (tc_watch(client, true, &r) < 0)
        r.count = 0;                    /* (no events: it reads every second) */
    struct tx_job_record found;
    bool have = false;
    for (;;) {
        struct tx_job_record *recs = NULL;
        uint32_t count = 0;
        if (fetch_jobs(client, &recs, &count) < 0)
            return;
        have = false;
        for (uint32_t i = 0; i < count && !have; i++)
            if (recs[i].job == job) {
                found = recs[i];
                have = true;
            }
        free(recs);
        if (!have || ended_state(found.state) || found.state == TX_WAITING ||
            found.state == TX_PAUSED)
            break;
        if (interrupted) {
            tc_control(client, TX_CANCEL, job, &r);
            command_error(&c, -EINTR, "cancelled job %llu", (unsigned long long)job);
            return;
        }
        err = tc_wait(client, 1000);
        if (err < 0 && err != -ETIMEDOUT && err != -EINTR)
            return;
    }
    if (!have) {
        command_error(&c, -ENOENT, "job %llu is gone", (unsigned long long)job);
        return;
    }
    if (c.json) {
        json_uint(&c, "job", job);
        json_string(&c, "state", state_word(found.state));
        json_uint(&c, "items_total", found.items_total);
        json_uint(&c, "items_left", found.items_left);
        json_uint(&c, "items_waiting", found.items_aside);
        json_string(&c, "why", found.text);
    }
    uint32_t left = 0;
    if (ended_state(found.state) && found.items_left > 0)
        left = show_left(client, job, "Not as the list says");
    if (found.state == TX_FINISHED) {
        if (!c.json)
            command_print(&c, "Checked %s against %s: %u of %u items as the list says.\n",
                          folder, list, found.items_total - left, found.items_total);
        if (left > 0)
            command_error(&c, 0, "%u file%s not as the list says", left,
                          left == 1 ? " is" : "s are");
    } else if (found.state == TX_WAITING) {
        command_error(&c, 0, "%u file%s couldn't be read: retry or skip in Transfers (job %llu)",
                      found.items_aside, found.items_aside == 1 ? "" : "s",
                      (unsigned long long)job);
    } else {
        command_error(&c, 0, "job %llu is %s: %s", (unsigned long long)job,
                      state_word(found.state), found.text);
    }
}

/* An ended job's checksums as a b2sum list, on standard output. */
static void do_sums(struct tc_client *client, uint64_t job)
{
    uint32_t from = 0, lines = 0, left_out = 0;
    if (c.json)
        json_array(&c, "sums");
    do {
        struct tx_sum_record *sums = NULL;
        uint32_t count = 0, next = 0;
        struct tx_reply r;
        int err = tc_sums(client, job, from, &sums, &count, &next, &r);
        if (err < 0) {
            char what[48];
            snprintf(what, sizeof what, "no checksums of job %llu", (unsigned long long)job);
            refused(what, err, &r);
            break;
        }
        for (uint32_t i = 0; i < count; i++) {
            char line[TL_LINE_MAX];
            int n = tl_line(sums[i].sum, sums[i].path, line, sizeof line);
            if (n < 0) {
                /* No b2sum line for it (an empty path: transferk's bug):
                 * counted and said below, never a shorter list that looks
                 * whole (audit 16, L14). */
                left_out++;
                continue;
            }
            if (c.json) {
                char hex[2 * TJ_SUM_SIZE + 1];
                for (int b = 0; b < TJ_SUM_SIZE; b++)
                    snprintf(hex + 2 * b, 3, "%02x", sums[i].sum[b]);
                json_object(&c, NULL);
                json_uint(&c, "item", sums[i].item);
                json_string(&c, "path", sums[i].path);
                json_string(&c, "blake2b", hex);
                json_end_object(&c);
            } else {
                command_print_text(&c, line);     /* its own line, ended; names escaped by tl_line */
            }
            lines++;
        }
        free(sums);
        from = next;
    } while (from != 0);
    if (c.json)
        json_end_array(&c);
    if (left_out > 0)
        command_error(&c, -EINVAL, "%u checksum%s of job %llu left out: no b2sum line can "
                      "name %s (an empty path from transferk), so the list is not whole",
                      left_out, left_out == 1 ? "" : "s", (unsigned long long)job,
                      left_out == 1 ? "it" : "them");
    else if (!c.json && lines == 0 && c.status == 0)
        command_error(&c, -ENOENT, "job %llu has no checksums (a delete, or a move by "
                                   "renaming, reads no file)", (unsigned long long)job);
}

/* --------------------------------------------- copy, move and delete -- */

struct run {
    struct tb_batch batch;
    uint64_t        shown_at;           /* the progress line, last drawn    */
    size_t          shown_length;
    bool            line;               /* a progress line is on screen     */
    const char     *verb;               /* "Copying"                        */
};

static void clear_line(struct run *run)
{
    if (!run->line)
        return;
    command_print(&c, "\r%*s\r", (int)run->shown_length, "");
    command_flush(&c);
    run->line = false;
}

static void on_progress(void *arg, const struct tx_progress *p, uint64_t before_bytes,
                        uint32_t before_items)
{
    (void)before_bytes;
    (void)before_items;
    struct run *run = arg;
    if (c.json || command_output_redirected())
        return;
    uint64_t now = uptime_ms();
    if (run->line && now - run->shown_at < 500)
        return;
    char done[96], text[200], speed[32] = "";
    progress_text(p->bytes_done, p->bytes_total, p->items_done, p->items_total, done,
                  sizeof done);
    if (p->bytes_per_s > 0) {
        char rate[24];
        command_size_text(p->bytes_per_s, rate, sizeof rate);
        snprintf(speed, sizeof speed, "%s/s", rate);
    }
    int n = snprintf(text, sizeof text, "%s %s: %s %s%s", run->verb, p->title, done, speed,
                     p->state == TX_QUEUED ? " (waits for its disk)" : "");
    size_t length = n < 0 ? 0 : (size_t)n >= sizeof text ? sizeof text - 1 : (size_t)n;
    command_print(&c, "\r%s", text);
    if (length < run->shown_length)
        command_print(&c, "%*s", (int)(run->shown_length - length), "");
    command_flush(&c);
    run->shown_length = length > run->shown_length ? length : run->shown_length;
    run->shown_at = now;
    run->line = true;
}

static bool batch_cancelled(void *arg)
{
    (void)arg;
    return interrupted;
}

static void batch_note(void *arg, const char *what, const char *why)
{
    clear_line(arg);
    command_error(&c, 0, "%s: %s", what, why);
}

static void on_job(void *arg, uint64_t job, struct tb_item *const *at, uint32_t n)
{
    struct run *run = arg;
    if (c.json) {
        json_object(&c, NULL);
        json_uint(&c, "job", job);
        json_uint(&c, "items", n);
        json_end_object(&c);
    } else if (run->batch.queue_only) {
        command_print(&c, "Queued job %llu: %s %u item%s (%s%s).\n",
                      (unsigned long long)job, op_word(at[0]->op, at[0]->flags), n,
                      n == 1 ? "" : "s", path_name(at[0]->source), n > 1 ? " and more" : "");
    }
}

static int conflict_from_setting(bool *rename)
{
    *rename = false;
    if (opt.conflicts >= 0)
        return opt.conflicts;
    *rename = system_name_clash_load() == SYSTEM_CLASH_RENAME;
    return *rename ? TJ_KEEP_BOTH : TJ_ASK;
}

static void do_work(const char *action, char **words, int count)
{
    uint8_t op = strcmp(action, "copy") == 0 ? TJ_COPY
                 : strcmp(action, "move") == 0 ? TJ_MOVE : TJ_DELETE;
    int sources = op == TJ_DELETE ? count : count - 1;
    char dest[FILE_PATH_MAX] = "";
    if (op != TJ_DELETE) {
        struct file_info info;
        if (command_path(&c, words[count - 1], dest) < 0)
            return;
        int err = file_stat(dest, &info);
        if (err < 0) {
            command_fail(&c, "use", dest, err);
            return;
        }
        if (info.type != FILE_TYPE_DIR) {
            command_error(&c, -ENOTDIR, "%s is not a folder: %s puts things into a folder",
                          dest, action);
            return;
        }
    }
    bool rename = false;
    uint8_t conflict = op == TJ_DELETE ? TJ_ASK : (uint8_t)conflict_from_setting(&rename);
    uint32_t flags = (opt.verify ? TJ_VERIFY : 0);
    if (op == TJ_DELETE && opt.trash) {
        op = TJ_MOVE;                   /* a Move to Trash (protocol.h)    */
        conflict = TJ_KEEP_BOTH;
        flags |= TJ_TRASH;
    }
    /* The Trash's files folder: a delete there is an erase (its notes go). */
    char trash_files[FILE_PATH_MAX] = "";
    if (op == TJ_DELETE) {
        char trash[FILE_PATH_MAX];
        int err = opt.trash_at != NULL ? command_path(&c, opt.trash_at, trash)
                                       : trash_folder(trash);
        if (err < 0 || trash_files_folder(trash, trash_files) < 0)
            trash_files[0] = '\0';     /* no Trash: nothing in it to erase */
    }

    struct run *run = calloc(1, sizeof *run);
    struct tb_item *items = calloc((size_t)sources, sizeof *items);
    char (*paths)[FILE_PATH_MAX] = calloc((size_t)sources, sizeof *paths);
    char (*names)[TJ_NAME_MAX] = calloc((size_t)sources, sizeof *names);
    if (run == NULL || items == NULL || paths == NULL || names == NULL) {
        command_error(&c, -ENOMEM, "not enough memory for %d items", sources);
        goto out;
    }
    size_t n = 0;
    for (int i = 0; i < sources; i++) {
        struct file_info info;
        if (command_path(&c, words[i], paths[n]) < 0)
            continue;
        int err = file_lstat(paths[n], &info);
        if (err < 0) {
            command_fail(&c, action, paths[n], err);
            continue;
        }
        if (op != TJ_DELETE && (flags & TJ_TRASH) == 0 && info.type == FILE_TYPE_DIR &&
            path_is_within(dest, paths[n])) {
            command_error(&c, -EINVAL, "can't %s the folder %s into itself", action, paths[n]);
            continue;
        }
        char parent[FILE_PATH_MAX];
        path_parent(paths[n], parent);
        if (op == TJ_MOVE && !(flags & TJ_TRASH) && strcmp(parent, dest) == 0) {
            command_error(&c, -EINVAL, "%s is in %s already", path_name(paths[n]), dest);
            continue;
        }
        struct tb_item *it = &items[n];
        it->source = paths[n];
        it->dest = op == TJ_DELETE || (flags & TJ_TRASH) ? NULL : dest;
        it->op = op;
        it->conflict = conflict;
        it->flags = flags;
        if (op == TJ_DELETE && trash_files[0] != '\0' && strcmp(parent, trash_files) == 0)
            it->flags |= TJ_TRASH;      /* an erase from the Trash         */
        /* "Rename" and a copy into its own folder: a free name now, so a
         * taken folder becomes "x (2)", not merged (as Files does). */
        if (op == TJ_COPY || (op == TJ_MOVE && !(flags & TJ_TRASH) && rename)) {
            if (tb_free_name(paths[n], dest, rename, names[n])) {
                it->name = names[n];
                it->conflict = TJ_KEEP_BOTH;
            }
        }
        n++;
    }
    if (n == 0)
        goto out;

    const char *verb = (flags & TJ_TRASH) ? "Moving to the Trash"
                       : op == TJ_COPY    ? "Copying"
                       : op == TJ_MOVE    ? "Moving" : "Deleting";
    if (c.preview) {
        if (c.json) {
            json_string(&c, "action", (flags & TJ_TRASH) ? "trash" : action);
            json_uint(&c, "items", n);
            json_string(&c, "result", "would do");
        } else {
            command_print(&c, "Would %s %zu item%s%s%s", (flags & TJ_TRASH) ? "move" : action,
                          n, n == 1 ? "" : "s", dest[0] ? " to " : "", dest);
            if (flags & TJ_TRASH)
                command_print(&c, " to the Trash");
            if (op != TJ_DELETE && !(flags & TJ_TRASH))
                command_print(&c, " (a name that is taken: %s)", conflict_word(conflict));
            command_print(&c, ".\n");
        }
        goto out;
    }

    struct tc_client client;
    if (connect(&client) < 0)
        goto out;
    if (opt.wait && signal_handle(SIGINT, on_interrupt, 0) < 0)
        command_error(&c, 0, "Ctrl+C can't cancel the job (no handler): it stops only "
                             "the command");
    run->verb = verb;
    run->batch = (struct tb_batch){
        .items = items, .count = n, .on_progress = on_progress, .cancelled = batch_cancelled,
        .note = batch_note, .on_job = on_job, .arg = run, .queue_only = !opt.wait,
    };
    if (c.json) {
        json_string(&c, "action", (flags & TJ_TRASH) ? "trash" : action);
        if (dest[0] != '\0')
            json_string(&c, "dest", dest);
        if (op != TJ_DELETE && !(flags & TJ_TRASH))
            json_string(&c, "conflicts", conflict_word(conflict));
        json_bool(&c, "verify", (flags & TJ_VERIFY) != 0);
        json_bool(&c, "wait", opt.wait);
        json_array(&c, "jobs");
    }
    int err = tb_run(&client, &run->batch);
    clear_line(run);
    if (c.json)
        json_end_array(&c);
    tc_close(&client);
    struct tb_batch *b = &run->batch;
    if (err < 0 && err != -ECANCELED && b->failures == 0)
        command_error(&c, err, "the transfer stopped: %s", error_name(err));

    if (c.json && opt.wait) {
        json_array(&c, "items");
        for (size_t i = 0; i < n; i++) {
            json_object(&c, NULL);
            json_string(&c, "path", items[i].source);
            json_bool(&c, "done", items[i].done);
            if (items[i].done && items[i].landed[0] != '\0')
                json_string(&c, "landed", items[i].landed);
            json_end_object(&c);
        }
        json_end_array(&c);
        json_uint(&c, "items_done", b->items_done);
        json_uint(&c, "bytes", b->bytes);
        json_uint(&c, "renamed", b->renamed);
        json_uint(&c, "waiting", b->waiting);
        json_bool(&c, "paused", b->paused);
        json_string(&c, "paused_why", b->paused_why);
        json_bool(&c, "cancelled", b->was_cancelled);
    }
    if (!opt.wait) {
        if (!c.json && b->jobs > 0)
            command_print(&c, "See it with: transfer show %llu (or the Transfers window)\n",
                          (unsigned long long)b->last_job);
        goto out;
    }
    if (b->was_cancelled) {
        command_error(&c, -ECANCELED, "cancelled: %u of %zu items were done before",
                      b->tops_done, n);
        goto out;
    }
    if (!c.json && b->tops_done > 0) {
        char size[24];
        command_size_text(b->bytes, size, sizeof size);
        const char *done = (flags & TJ_TRASH) ? "Moved"
                           : op == TJ_COPY    ? "Copied"
                           : op == TJ_MOVE    ? "Moved" : "Deleted";
        command_print(&c, "%s %u item%s%s%s (%u files and folders in all", done,
                      b->tops_done, b->tops_done == 1 ? "" : "s",
                      (flags & TJ_TRASH) ? " to the Trash" : dest[0] ? " to " : "", dest,
                      b->items_done);
        if (op == TJ_COPY || (op == TJ_MOVE && !(flags & TJ_TRASH)))
            command_print(&c, ", %s", size);
        command_print(&c, ").\n");
        if (b->renamed > 0)
            command_print(&c, "%u got a new name: the name was taken.\n", b->renamed);
    }
    if (b->waiting > 0)
        command_error(&c, 0, "%u item%s wait for you (a taken name or an error): decide in "
                      "the Transfers window, or see transfer show %llu", b->waiting,
                      b->waiting == 1 ? "" : "s", (unsigned long long)b->last_job);
    if (b->paused)
        command_error(&c, 0, "a job paused: %s (transfer resume %llu goes on)", b->paused_why,
                      (unsigned long long)b->last_job);
out:
    free(names);
    free(paths);
    free(items);
    free(run);
}

/* ---------------------------------------------------------- selftest -- */

static int64_t tk_pid;

static void stop_transferk(void)
{
    if (tk_pid <= 0)
        return;
    (void)kill(tk_pid);
    int code;
    (void)wait_child(tk_pid, &code);
    tk_pid = 0;
}

/* A transferk of the test's own, published as `name`, its journals and
 * Trash in `dir`, so nothing touches the person's. */
static bool start_transferk(const char *dir, const char *name)
{
    char config[FILE_PATH_MAX], trash[FILE_PATH_MAX];
    snprintf(config, sizeof config, "%s/transferk", dir);
    snprintf(trash, sizeof trash, "%s/trash", dir);
    const char *argv[] = { "/bin/transferk", "--test-port", name, "--config", config,
                           "--trash", trash };
    tk_pid = spawn("/bin/transferk", argv, 7);
    if (tk_pid <= 0)
        return false;
    uint64_t until = uptime_ms() + 5000;
    for (;;) {
        struct tc_client t;
        if (tc_connect_name(&t, name) == 0) {
            tc_close(&t);
            return true;
        }
        if (uptime_ms() >= until) {
            stop_transferk();
            return false;
        }
        sleep_ms(10);
    }
}

static bool exists(const char *path)
{
    struct file_info info;
    return file_lstat(path, &info) == 0;
}

/* The first "job":N in `out` (JSON), 0 if none. */
static uint64_t job_in(const char *out)
{
    const char *p = strstr(out, "\"job\":");
    uint64_t n = 0;
    if (p == NULL)
        return 0;
    for (p += 6; *p >= '0' && *p <= '9'; p++)
        n = n * 10 + (uint64_t)(*p - '0');
    return n;
}

/* Until `path` is there (a queued job), at most 5 s. */
static bool appears(const char *path)
{
    uint64_t until = uptime_ms() + 5000;
    while (!exists(path)) {
        if (uptime_ms() >= until)
            return false;
        sleep_ms(20);
    }
    return true;
}

/* Ctrl+C during --wait cancels the job, not only the command (TR4
 * review: the wait used to swallow the signal). A copy of many small
 * files, the command run as its own process, SIGINT once its job runs:
 * exit 1 and the job cancelled. The number of failures. */
#define CTRL_C_FILES 1500

static int ctrl_c_cancels(const char *dir, const char *name, const char *service)
{
    int failures = 0;
    char big[FILE_PATH_MAX], to[FILE_PATH_MAX], path[FILE_PATH_MAX];
    snprintf(big, sizeof big, "%s/many", dir);
    snprintf(to, sizeof to, "%s/many-to", dir);
    bool made = dir_create(big) == 0 && dir_create(to) == 0;
    for (int i = 0; made && i < CTRL_C_FILES; i++) {
        snprintf(path, sizeof path, "%s/f%04d", big, i);
        made = file_save_atomic(path, "x", 1) == 0;
    }
    COMMAND_CHECK(failures, made, "made the files to copy");
    if (!made)
        return failures;
    struct tc_client t;
    COMMAND_CHECK(failures, tc_connect_name(&t, name) == 0, "connect to watch");
    if (t.service < 0)
        return failures;
    const char *argv[] = { "/bin/transfer", service, "copy", "--wait", big, to };
    int64_t pid = spawn("/bin/transfer", argv, 6);
    COMMAND_CHECK(failures, pid > 0, "started the command");
    uint64_t job = 0;
    for (uint64_t until = uptime_ms() + 10000; pid > 0 && job == 0 && uptime_ms() < until;) {
        struct tx_job_record *recs = NULL;
        uint32_t n = 0;
        struct tx_reply r;
        if (tc_list(&t, &recs, &n, &r) == 0)
            for (uint32_t i = 0; i < n; i++)
                if (recs[i].op == TJ_COPY && recs[i].state == TX_RUNNING &&
                    recs[i].items_done > 0)
                    job = recs[i].job;
        free(recs);
        if (job == 0)
            sleep_ms(2);
    }
    COMMAND_CHECK(failures, job != 0, "the copy is running");
    if (pid > 0) {
        if (job != 0)
            (void)signal_send(pid, SIGINT);
        else
            (void)kill(pid);
        int code = -1;
        (void)wait_child(pid, &code);
        if (job != 0)
            COMMAND_CHECK(failures, code == 1, "Ctrl+C: exit 1");
    }
    uint8_t state = 0;
    struct tx_job_record *recs = NULL;
    uint32_t n = 0;
    struct tx_reply r;
    if (job != 0 && tc_list(&t, &recs, &n, &r) == 0)
        for (uint32_t i = 0; i < n; i++)
            if (recs[i].job == job)
                state = recs[i].state;
    free(recs);
    if (job != 0)
        COMMAND_CHECK(failures, state == TX_CANCELLED, "Ctrl+C cancelled the job");
    tc_close(&t);
    return failures;
}

/* TR5: a copy's checksums as a b2sum list; its undo leaves a file
 * changed since, says so and exits 1; undone once only; cancel --remove
 * on an ended job undoes it; a delete for good can't be undone. */
static int undo_and_sums(const char *dir, const char *service)
{
    int failures = 0;
    char src[FILE_PATH_MAX], dst[FILE_PATH_MAX], x[FILE_PATH_MAX], y[FILE_PATH_MAX];
    char dx[FILE_PATH_MAX], dy[FILE_PATH_MAX], idw[24], out[4096], want[TL_LINE_MAX];
    snprintf(src, sizeof src, "%s/u-src", dir);
    snprintf(dst, sizeof dst, "%s/u-dst", dir);
    snprintf(x, sizeof x, "%s/x.txt", src);
    snprintf(y, sizeof y, "%s/y.txt", src);
    snprintf(dx, sizeof dx, "%s/x.txt", dst);
    snprintf(dy, sizeof dy, "%s/y.txt", dst);
    COMMAND_CHECK(failures, dir_create(src) == 0 && dir_create(dst) == 0 &&
                            file_save_atomic(x, "xx", 2) == 0 &&
                            file_save_atomic(y, "yyy", 3) == 0, "undo: make the files");
    const char *copy[] = { "transfer", service, "--json", "copy", "--wait", x, y, dst };
    COMMAND_CHECK(failures, command_run_capture(copy, 8, out, sizeof out) == 0 &&
                            exists(dx) && exists(dy), "undo: the copy");
    uint64_t job = job_in(out);
    snprintf(idw, sizeof idw, "%llu", (unsigned long long)job);

    /* Its checksums: b2sum lines, BLAKE2b-512 of what was copied. */
    const char *sums[] = { "transfer", service, "sums", idw };
    uint8_t sum[TJ_SUM_SIZE];
    blake2b("xx", 2, sum);
    COMMAND_CHECK(failures, tl_line(sum, "x.txt", want, sizeof want) > 0 &&
                            command_run_capture(sums, 4, out, sizeof out) == 0 &&
                            command_contains(out, want), "sums: a b2sum line per file");
    const char *sums_json[] = { "transfer", service, "--json", "sums", idw };
    COMMAND_CHECK(failures, command_run_capture(sums_json, 5, out, sizeof out) == 0 &&
                            command_contains(out, "\"path\":\"y.txt\"") &&
                            command_contains(out, "\"blake2b\":\""), "sums --json");

    /* The person changes one copy; the undo leaves it, says so, exit 1. */
    COMMAND_CHECK(failures, file_save_atomic(dx, "XX!", 3) == 0, "undo: change a copy");
    const char *show[] = { "transfer", service, "show", idw };
    COMMAND_CHECK(failures, command_run_capture(show, 4, out, sizeof out) == 0 &&
                            command_contains(out, "Can be undone"), "show: can be undone");
    const char *undo[] = { "transfer", service, "undo", "--wait", idw };
    COMMAND_CHECK(failures, command_run_capture(undo, 5, out, sizeof out) == 1 &&
                            command_contains(out, "undid job") &&
                            command_contains(out, "Left as they were") &&
                            command_contains(out, dx) && command_contains(out, "changed") &&
                            exists(dx) && !exists(dy) && exists(x) && exists(y),
                  "undo --wait: the changed copy left and listed, exit 1");
    COMMAND_CHECK(failures, command_run_capture(show, 4, out, sizeof out) == 0 &&
                            command_contains(out, "Undone by job"), "show: undone");
    COMMAND_CHECK(failures, command_run_capture(undo, 5, out, sizeof out) == 1 &&
                            command_contains(out, "already"), "undo twice: refused");

    /* cancel --remove of an ended job: its undo. */
    const char *again[] = { "transfer", service, "--json", "copy", "--wait", y, dst };
    COMMAND_CHECK(failures, command_run_capture(again, 7, out, sizeof out) == 0 && exists(dy),
                  "copy again");
    snprintf(idw, sizeof idw, "%llu", (unsigned long long)job_in(out));
    const char *remove[] = { "transfer", service, "cancel", "--remove", idw };
    COMMAND_CHECK(failures, command_run_capture(remove, 5, out, sizeof out) == 0 &&
                            command_contains(out, "had ended: undoing it"),
                  "cancel --remove of an ended job undoes it");
    for (int i = 0; i < 100 && exists(dy); i++)
        sleep_ms(50);
    COMMAND_CHECK(failures, !exists(dy) && exists(y), "... and the copy goes");

    /* A check of the sources against a list: one differs, exit 1; then
     * a list that is right, exit 0; nothing changed. */
    char list[FILE_PATH_MAX], text[2 * TL_LINE_MAX], line[TL_LINE_MAX];
    snprintf(list, sizeof list, "%s/l.b2sum", src);
    blake2b("xx", 2, sum);
    int n1 = tl_line(sum, "x.txt", text, sizeof text);
    blake2b("not y", 5, sum);
    int n2 = tl_line(sum, "y.txt", line, sizeof line);
    COMMAND_CHECK(failures, n1 > 0 && n2 > 0, "check: lines");
    if (n1 > 0 && n2 > 0) {
        memcpy(text + n1, line, (size_t)n2 + 1);
        COMMAND_CHECK(failures, file_save_atomic(list, text, strlen(text)) == 0, "check: list");
        const char *check[] = { "transfer", service, "check", "--wait", list };
        COMMAND_CHECK(failures, command_run_capture(check, 5, out, sizeof out) == 1 &&
                                command_contains(out, "Not as the list says") &&
                                command_contains(out, y) && command_contains(out, "differs") &&
                                exists(x) && exists(y),
                      "check --wait: the file that differs listed, exit 1");
        blake2b("yyy", 3, sum);
        n2 = tl_line(sum, "y.txt", line, sizeof line);
        memcpy(text + n1, line, (size_t)n2 + 1);
        COMMAND_CHECK(failures, file_save_atomic(list, text, strlen(text)) == 0 &&
                                command_run_capture(check, 5, out, sizeof out) == 0 &&
                                command_contains(out, "as the list says"),
                      "check --wait: all as the list says, exit 0");
        const char *nowhere[] = { "transfer", service, "check", list, "/no/such/folder" };
        COMMAND_CHECK(failures, command_run_capture(nowhere, 5, out, sizeof out) == 1,
                      "check: a folder that isn't there");
        const char *bare[] = { "transfer", "check" };
        COMMAND_CHECK(failures, command_run_capture(bare, 2, out, sizeof out) == 2,
                      "check needs a list");
    }

    /* A delete for good: no undo, no checksums; --remove only with cancel. */
    const char *del[] = { "transfer", service, "--json", "delete", "--wait", dx };
    COMMAND_CHECK(failures, command_run_capture(del, 6, out, sizeof out) == 0 && !exists(dx),
                  "delete");
    snprintf(idw, sizeof idw, "%llu", (unsigned long long)job_in(out));
    const char *undo_del[] = { "transfer", service, "undo", idw };
    COMMAND_CHECK(failures, command_run_capture(undo_del, 4, out, sizeof out) == 1 &&
                            command_contains(out, "for good"), "a delete can't be undone");
    const char *sums_del[] = { "transfer", service, "sums", idw };
    COMMAND_CHECK(failures, command_run_capture(sums_del, 4, out, sizeof out) == 1 &&
                            command_contains(out, "no checksums"), "a delete has no sums");
    const char *misplaced[] = { "transfer", "pause", "--remove", idw };
    COMMAND_CHECK(failures, command_run_capture(misplaced, 4, out, sizeof out) == 2,
                  "--remove is for cancel");
    return failures;
}

static int selftest(void)
{
    int failures = 0;
    char dir[FILE_PATH_MAX], src[FILE_PATH_MAX], dst[FILE_PATH_MAX], sub[FILE_PATH_MAX];
    char a[FILE_PATH_MAX], b[FILE_PATH_MAX], path[FILE_PATH_MAX], out[4096];
    char service[64], name[48];
    COMMAND_CHECK(failures, command_scratch("transfer", dir) == 0, "make the test folder");
    snprintf(src, sizeof src, "%s/src", dir);
    snprintf(dst, sizeof dst, "%s/dst", dir);
    snprintf(sub, sizeof sub, "%s/src/sub", dir);
    snprintf(a, sizeof a, "%s/a.txt", src);
    snprintf(b, sizeof b, "%s/b.txt", src);
    snprintf(path, sizeof path, "%s/c.txt", sub);
    COMMAND_CHECK(failures, dir_create(src) == 0 && dir_create(sub) == 0 &&
                            dir_create(dst) == 0 && file_save_atomic(a, "aaa", 3) == 0 &&
                            file_save_atomic(b, "bb", 2) == 0 &&
                            file_save_atomic(path, "c", 1) == 0, "make the files");
    snprintf(name, sizeof name, "transfer-selftest-%ld", (long)getpid());
    snprintf(service, sizeof service, "--service=%s", name);

    /* Words alone (no transferk needed). */
    uint64_t id = 0;
    COMMAND_CHECK(failures, parse_id("12", &id) && id == 12 && !parse_id("0", &id) &&
                            !parse_id("1x", &id) && !parse_id("", &id) &&
                            !parse_id("99999999999999999999", &id), "job ids are strict");
    COMMAND_CHECK(failures, strcmp(op_word(TJ_MOVE, TJ_TRASH), "trash") == 0 &&
                            strcmp(op_word(TJ_DELETE, TJ_TRASH), "empty-trash") == 0 &&
                            strcmp(conflict_word(TJ_REPLACE_OLDER), "replace-older") == 0 &&
                            strcmp(conflict_word(77), "?") == 0, "words");

    /* Called wrongly: exit 2, without transferk. */
    const char *none[] = { "transfer" };
    COMMAND_CHECK(failures, command_run_capture(none, 1, out, sizeof out) == 2, "no action");
    const char *bad_rule[] = { "transfer", "copy", "--conflicts=maybe", a, dst };
    COMMAND_CHECK(failures, command_run_capture(bad_rule, 5, out, sizeof out) == 2 &&
                            command_contains(out, "maybe"), "a rule it doesn't know");
    const char *verify_delete[] = { "transfer", "delete", "--verify", a };
    COMMAND_CHECK(failures, command_run_capture(verify_delete, 4, out, sizeof out) == 2,
                  "--verify is for copies");
    const char *bad_id[] = { "transfer", "show", "x1" };
    COMMAND_CHECK(failures, command_run_capture(bad_id, 3, out, sizeof out) == 2, "a bad id");
    const char *preview[] = { "transfer", "--preview", "copy", a, dst };
    snprintf(path, sizeof path, "%s/a.txt", dst);
    COMMAND_CHECK(failures, command_run_capture(preview, 5, out, sizeof out) == 0 &&
                            command_contains(out, "Would copy 1 item to ") && !exists(path),
                  "--preview does nothing");
    /* --preview --json is JSON, the preview inside it (audit 16, M4). */
    const char *pj_pause[] = { "transfer", "--preview", "--json", "pause", "5" };
    COMMAND_CHECK(failures, command_run_capture(pj_pause, 5, out, sizeof out) == 0 &&
                            command_json_whole(out) && command_contains(out, "\"would\":"),
                  "--preview --json pause");
    const char *pj_undo[] = { "transfer", "--preview", "--json", "undo", "5" };
    COMMAND_CHECK(failures, command_run_capture(pj_undo, 5, out, sizeof out) == 0 &&
                            command_json_whole(out) && command_contains(out, "\"would\":"),
                  "--preview --json undo");

    /* No transferk: said, exit 1. */
    const char *nobody[] = { "transfer", "--service=transfer-selftest-nobody", "copy", a, dst };
    COMMAND_CHECK(failures, command_run_capture(nobody, 5, out, sizeof out) == 1 &&
                            command_contains(out, "can't be reached") && !exists(path),
                  "no transferk: said");

    COMMAND_CHECK(failures, start_transferk(dir, name), "start a transferk of the test's");
    if (tk_pid > 0) {
        /* A copy, followed: a file and a folder. */
        const char *copy[] = { "transfer", service, "copy", "--wait", a, sub, dst };
        snprintf(path, sizeof path, "%s/sub/c.txt", dst);
        COMMAND_CHECK(failures, command_run_capture(copy, 7, out, sizeof out) == 0 &&
                                command_contains(out, "Copied 2 items") && exists(path),
                      "copy --wait");
        /* Again, keep both: new names. */
        const char *both[] = { "transfer", service, "copy", "--wait", "--conflicts=keep-both",
                               a, dst };
        snprintf(path, sizeof path, "%s/a (2).txt", dst);
        COMMAND_CHECK(failures, command_run_capture(both, 7, out, sizeof out) == 0 &&
                                command_contains(out, "got a new name") && exists(path),
                      "keep-both gives \"a (2).txt\"");
        /* Again, ask: it waits for the person; exit 1, said. */
        const char *ask[] = { "transfer", service, "--json", "copy", "--wait",
                              "--conflicts=ask", a, dst };
        COMMAND_CHECK(failures, command_run_capture(ask, 8, out, sizeof out) == 1 &&
                                command_contains(out, "\"waiting\":1") &&
                                command_contains(out, "wait for you"), "ask: waits, said");
        uint64_t waiting = job_in(out);
        COMMAND_CHECK(failures, waiting != 0, "the JSON names the job");
        char idtext[24];
        snprintf(idtext, sizeof idtext, "%llu", (unsigned long long)waiting);
        const char *show[] = { "transfer", service, "show", idtext };
        COMMAND_CHECK(failures, command_run_capture(show, 4, out, sizeof out) == 0 &&
                                command_contains(out, "Waiting for you") &&
                                command_contains(out, "a.txt - "), "show: what waits, why");
        const char *show_json[] = { "transfer", service, "--json", "show", "--files", idtext };
        COMMAND_CHECK(failures, command_run_capture(show_json, 6, out, sizeof out) == 0 &&
                                command_contains(out, "\"state\":\"waiting\"") &&
                                command_contains(out, "\"reason\":\"conflict\""),
                      "show --json --files");
        const char *list[] = { "transfer", service, "--json", "list" };
        COMMAND_CHECK(failures, command_run_capture(list, 4, out, sizeof out) == 0 &&
                                command_contains(out, "\"jobs\":[") &&
                                command_contains(out, "\"op\":\"copy\""), "list --json");
        const char *cancel[] = { "transfer", service, "cancel", idtext };
        COMMAND_CHECK(failures, command_run_capture(cancel, 4, out, sizeof out) == 0 &&
                                command_contains(out, "Cancelled job"), "cancel");
        COMMAND_CHECK(failures, command_run_capture(cancel, 4, out, sizeof out) == 1,
                      "cancel twice: refused, with its rule");
        const char *missing[] = { "transfer", service, "show", "999999" };
        COMMAND_CHECK(failures, command_run_capture(missing, 4, out, sizeof out) == 1 &&
                                command_contains(out, "there is no job"), "no such job");

        /* Queued, not followed: it lands by itself. */
        const char *queued[] = { "transfer", service, "copy", b, dst };
        snprintf(path, sizeof path, "%s/b.txt", dst);
        COMMAND_CHECK(failures, command_run_capture(queued, 5, out, sizeof out) == 0 &&
                                command_contains(out, "Queued job") && appears(path),
                      "copy without --wait");
        /* A move, followed. */
        char moved[FILE_PATH_MAX];
        snprintf(moved, sizeof moved, "%s/sub/a.txt", src);
        snprintf(path, sizeof path, "%s/a (2).txt", dst);
        const char *move[] = { "transfer", service, "move", "--wait", path, sub };
        snprintf(moved, sizeof moved, "%s/a (2).txt", sub);
        COMMAND_CHECK(failures, command_run_capture(move, 6, out, sizeof out) == 0 &&
                                command_contains(out, "Moved 1 item") && exists(moved) &&
                                !exists(path), "move --wait");
        /* A delete, followed. */
        snprintf(path, sizeof path, "%s/sub", dst);
        const char *del[] = { "transfer", service, "delete", "--wait", path };
        COMMAND_CHECK(failures, command_run_capture(del, 5, out, sizeof out) == 0 &&
                                command_contains(out, "Deleted 1 item") && !exists(path),
                      "delete --wait");
        /* To the Trash (the test's own). */
        snprintf(path, sizeof path, "%s/b.txt", dst);
        const char *trash[] = { "transfer", service, "delete", "--trash", "--wait", path };
        COMMAND_CHECK(failures, command_run_capture(trash, 6, out, sizeof out) == 0 &&
                                command_contains(out, "Moved 1 item to the Trash") &&
                                !exists(path), "delete --trash");
        /* A delete in the Trash is an erase: its note goes too. */
        char trash_at[FILE_PATH_MAX + 16], note[FILE_PATH_MAX];
        snprintf(trash_at, sizeof trash_at, "--trash-at=%s/trash", dir);
        snprintf(path, sizeof path, "%s/trash/files/b.txt", dir);
        snprintf(note, sizeof note, "%s/trash/info/b.txt.trashinfo", dir);
        COMMAND_CHECK(failures, exists(path) && exists(note), "in the test's Trash, noted");
        const char *erase[] = { "transfer", service, trash_at, "delete", "--wait", path };
        COMMAND_CHECK(failures, command_run_capture(erase, 6, out, sizeof out) == 0 &&
                                !exists(path) && !exists(note), "an erase from the Trash");
        failures += undo_and_sums(dir, service);
        /* Wrong paths: said, the job not made. */
        snprintf(path, sizeof path, "%s/nothing", dir);
        const char *gone[] = { "transfer", service, "copy", path, dst };
        COMMAND_CHECK(failures, command_run_capture(gone, 5, out, sizeof out) == 1 &&
                                command_contains(out, "there is no "), "a missing source");
        const char *not_folder[] = { "transfer", service, "copy", b, a };
        COMMAND_CHECK(failures, command_run_capture(not_folder, 5, out, sizeof out) == 1 &&
                                command_contains(out, "is not a folder"), "into a file");
        const char *itself[] = { "transfer", service, "copy", src, sub };
        COMMAND_CHECK(failures, command_run_capture(itself, 5, out, sizeof out) == 1 &&
                                command_contains(out, "into itself"), "not into itself");
        failures += ctrl_c_cancels(dir, name, service);
        stop_transferk();
    }
    command_scratch_remove(dir);
    printf("transfer selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

/* ------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();

    /* Options anywhere before "--"; the rest are the action and its words. */
    char **words = calloc((size_t)argc + 1, sizeof *words);
    if (words == NULL) {
        command_error(&c, -ENOMEM, "not enough memory");
        return command_end(&c);
    }
    int count = 0;
    bool options = true;
    for (int i = 1; i < argc; i++) {
        const char *w = argv[i];
        if (options && strcmp(w, "--") == 0) {
            options = false;
        } else if (options && strcmp(w, "--wait") == 0) {
            opt.wait = true;
        } else if (options && strcmp(w, "--verify") == 0) {
            opt.verify = true;
        } else if (options && strcmp(w, "--trash") == 0) {
            opt.trash = true;
        } else if (options && strcmp(w, "--files") == 0) {
            opt.files = true;
        } else if (options && strcmp(w, "--remove") == 0) {
            opt.remove = true;
        } else if (options && strncmp(w, "--conflicts=", 12) == 0) {
            opt.conflicts = -1;
            for (unsigned k = 0; k < CONFLICT_WORDS; k++)
                if (conflict_words[k] != NULL && strcmp(w + 12, conflict_words[k]) == 0)
                    opt.conflicts = (int)k;
            if (opt.conflicts < 0) {
                free(words);
                return command_usage(&c, "no rule \"%s\" (ask, keep-both, replace-older, "
                                     "replace or skip)", w + 12);
            }
        } else if (options && strncmp(w, "--service=", 10) == 0 && w[10] != '\0') {
            opt.service = w + 10;
        } else if (options && strncmp(w, "--trash-at=", 11) == 0 && w[11] != '\0') {
            opt.trash_at = w + 11;
        } else if (options && w[0] == '-' && w[1] != '\0') {
            free(words);
            return command_usage(&c, "no option %s", w);
        } else {
            words[count++] = argv[i];
        }
    }
    if (count == 0) {
        free(words);
        return command_usage(&c, "say what to do: copy, move, delete, list, show, pause, "
                             "resume, cancel, allow, deny, undo, sums or check");
    }
    const char *action = words[0];
    bool work = strcmp(action, "copy") == 0 || strcmp(action, "move") == 0 ||
                strcmp(action, "delete") == 0;
    bool control = strcmp(action, "pause") == 0 || strcmp(action, "resume") == 0 ||
                   strcmp(action, "cancel") == 0 || strcmp(action, "allow") == 0 ||
                   strcmp(action, "deny") == 0;
    bool reading = strcmp(action, "list") == 0 || strcmp(action, "show") == 0 ||
                   strcmp(action, "sums") == 0;
    bool undo = strcmp(action, "undo") == 0;
    bool check = strcmp(action, "check") == 0;
    /* Options that make no sense for the action are refused, not ignored. */
    if (opt.trash_at != NULL && opt.service == NULL) {
        free(words);
        return command_usage(&c, "--trash-at goes with --service (for tests)");
    }
    const char *misplaced = NULL;
    if (!work && opt.conflicts >= 0)
        misplaced = "--conflicts";
    else if (!work && !undo && !check && opt.wait)
        misplaced = "--wait";
    else if (opt.remove && strcmp(action, "cancel") != 0)
        misplaced = "--remove";
    else if (opt.verify && strcmp(action, "copy") != 0)
        misplaced = "--verify";
    else if (opt.trash && strcmp(action, "delete") != 0)
        misplaced = "--trash";
    else if (opt.conflicts >= 0 && strcmp(action, "delete") == 0)
        misplaced = "--conflicts";
    else if (opt.files && strcmp(action, "show") != 0)
        misplaced = "--files";
    if (misplaced != NULL) {
        free(words);
        return command_usage(&c, "%s isn't for %s", misplaced, action);
    }
    uint64_t job = 0;
    if (!work && !control && !reading && !undo && !check) {
        free(words);
        return command_usage(&c, "no action \"%s\"", action);
    }
    if (strcmp(action, "list") == 0 && count != 1) {
        free(words);
        return command_usage(&c, "list takes no more words");
    }
    if ((control || undo || strcmp(action, "show") == 0 || strcmp(action, "sums") == 0) &&
        (count != 2 || !parse_id(words[1], &job))) {
        free(words);
        return command_usage(&c, "%s needs one job number (transfer list shows them)", action);
    }

    if (check && (count < 2 || count > 3)) {
        free(words);
        return command_usage(&c, "check needs a LIST and, if it isn't the list's own, a FOLDER");
    }
    if (strcmp(action, "delete") == 0 && count < 2) {
        free(words);
        return command_usage(&c, "delete needs at least one PATH");
    }
    if (work && strcmp(action, "delete") != 0 && count < 3) {
        free(words);
        return command_usage(&c, "%s needs FROM... and a FOLDER", action);
    }
    if (work) {
        do_work(action, words + 1, count - 1);
    } else if (control && c.preview) {
        do_control(NULL, action, job);
    } else if (undo && c.preview) {
        do_undo(NULL, job);
    } else {
        struct tc_client client;
        if (connect(&client) == 0) {
            if (strcmp(action, "list") == 0)
                do_list(&client);
            else if (strcmp(action, "show") == 0)
                do_show(&client, job);
            else if (strcmp(action, "sums") == 0)
                do_sums(&client, job);
            else if (undo)
                do_undo(&client, job);
            else if (check)
                do_check(&client, words[1], count == 3 ? words[2] : NULL);
            else
                do_control(&client, action, job);
            tc_close(&client);
        }
    }
    free(words);
    return command_end(&c);
}

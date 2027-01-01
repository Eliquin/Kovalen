/*
 * view.c - the Transfers window on the toolkit (kui): what it shows
 * (tw_view) and what each control does (tw_update). transfers.h has the
 * picture and the rules; model.c talks to transferk.
 *
 * Every control has a key, so its id is stable for agents and for the
 * self-test. The texts that carry the state (a job's title and numbers, a
 * file's state) have no .name of their own: the meaning tree names them
 * by what they show, so an agent reads the words the person sees. Every
 * button that changes a job or a file is KUI_PERSON_ONLY.
 *
 * THE FILE LIST is a kui list of the chosen filter's rows: kui says which
 * rows are in sight, the view writes that into the state's want_first /
 * want_count (the one thing the view changes: through `user`, which is
 * the state), and the next tick reads exactly those rows from transferk.
 * A row not read yet shows as "..." for that moment.
 */
#include "transfers.h"
#include "transfer/policy.h"
#include "wm/protocol.h"

#define SIDE_W      220
#define ROW_H       38
#define COL_SIZE    84
#define COL_STATE   190
#define COL_ACTIONS 200
#define BUTTON_H    28

static const char *const section_titles[TW_SECTIONS] = {
    "Running", "Waiting for you", "Queued", "History",
};

static void side_view(kui_ui *ui, struct transfers *t)
{
    kui_column(ui, KUI_KEY("side"), .width = KUI_FIXED(SIDE_W), .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_SIDEBAR), .pad = KUI_EDGES(8), .gap = 2) {
        kui_text(ui, "Transfers", KUI_KEY("title"), .font = KUI_FONT(KUI_F_SUBTITLE),
                 .pad = KUI_EDGES(8));
        static char labels[TW_SECTIONS][48];
        for (int s = 0; s < TW_SECTIONS; s++) {
            uint32_t n = tw_section_count(t, (enum tw_section)s);
            if (n > 0)
                snprintf(labels[s], sizeof labels[s], "%s \xC2\xB7 %u", section_titles[s], n);
            else
                snprintf(labels[s], sizeof labels[s], "%s", section_titles[s]);
            kui_nav(ui, labels[s], KUI_KEY_N("section", (uint64_t)s), .msg = MSG_SECTION_FIRST + (uint32_t)s, .checked = t->section == (enum tw_section)s, .width = KUI_GROW,
                    .name = section_titles[s]);
        }
        kui_separator(ui);
        if (t->section == TW_HISTORY && t->connected)
            kui_button(ui, "Check a folder\xE2\x80\xA6", KUI_KEY("check"), .msg = MSG_CHECK,
                       .width = KUI_GROW, .height = KUI_FIXED(32), .flags = KUI_PERSON_ONLY,
                       .tooltip = "Read a folder's files against a b2sum list, such as "
                                  "Save checksums writes");
        uint32_t n = tw_section_count(t, t->section);
        if (n == 0 && t->connected)     /* (no return inside a kui block) */
            kui_text(ui, "Nothing here.", KUI_KEY("none"), .pad = KUI_EDGES(8),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
        static char titles[TX_JOBS_MAX][TX_NAME_MAX + 8], status[TX_JOBS_MAX][TX_TEXT_MAX];
        for (uint32_t i = 0; i < n && i < TX_JOBS_MAX; i++) {
            const struct tx_job_record *job = tw_section_job(t, t->section, i);
            snprintf(titles[i], sizeof titles[i], "%s", job->title);
            tw_job_status(job, status[i], sizeof status[i]);
            kui_nav(ui, titles[i], KUI_KEY_N("job", job->job), .msg = MSG_JOB_FIRST + i, .detail = status[i], .checked = job->job == t->chosen,
                    .width = KUI_GROW, .tooltip = job->agent != 0 ? "Asked by an agent" : NULL);
        }
    }
}

static void card(kui_ui *ui, uint64_t key, const char *label, const char *value)
{
    kui_card(ui, .key = key, .width = KUI_GROW, .gap = 2) {
        kui_text(ui, label, KUI_KEY("label"), .font = KUI_FONT(KUI_F_CAPTION),
                 .color = KUI_TOKEN(KUI_C_TEXT_3));
        kui_text(ui, value, KUI_KEY("value"), .font = KUI_FONT(KUI_F_SUBTITLE));
    }
}

/* The question under the header (TR5): what will happen, and the
 * choices; nothing is sent until one is pressed. */
static void ask_view(kui_ui *ui, const struct transfers *t, const struct tx_job_record *job)
{
    bool cancel = t->ask == TW_ASK_CANCEL && tw_section_of(job) != TW_HISTORY;
    bool undo = t->ask == TW_ASK_UNDO && tw_can_undo(job);
    if (t->ask_job != job->job || (!cancel && !undo))
        return;
    static char text[400], word[32];
    tw_ask_text(t, text, sizeof text);
    snprintf(word, sizeof word, "Undo %s",
             job->op == TJ_COPY ? "copy" : (job->flags & TJ_TRASH) ? "it" : "move");
    kui_card(ui, .key = kui_key("ask"), .width = KUI_GROW, .gap = 8) {
        kui_text(ui, text, KUI_KEY("ask-text"), .width = KUI_GROW, .flags = KUI_WRAP);
        kui_row(ui, KUI_KEY("ask-buttons"), .width = KUI_GROW, .gap = 8) {
            if (cancel) {
                kui_button(ui, "Keep what is done", KUI_KEY("ask-keep"), .msg = MSG_CANCEL,
                           .width = KUI_FIT, .height = KUI_FIXED(BUTTON_H),
                           .flags = KUI_PERSON_ONLY);
                kui_button(ui, "Remove what it made", KUI_KEY("ask-remove"),
                           .msg = MSG_CANCEL_REMOVE, .width = KUI_FIT,
                           .height = KUI_FIXED(BUTTON_H), .flags = KUI_PERSON_ONLY);
                kui_button(ui, "Go on", KUI_KEY("ask-close"), .msg = MSG_ASK_CLOSE,
                           .width = KUI_FIT, .height = KUI_FIXED(BUTTON_H));
            } else {
                kui_button(ui, word, KUI_KEY("ask-undo"), .msg = MSG_UNDO, .width = KUI_FIT,
                           .height = KUI_FIXED(BUTTON_H), .flags = KUI_PERSON_ONLY);
                kui_button(ui, "Keep", KUI_KEY("ask-close"), .msg = MSG_ASK_CLOSE,
                           .width = KUI_FIT, .height = KUI_FIXED(BUTTON_H));
            }
        }
    }
}

static void head_view(kui_ui *ui, struct transfers *t, const struct tx_job_record *job)
{
    static char title[96], line[TX_NAME_MAX + TJ_PATH_MAX + 64];
    tw_job_title(job, title, sizeof title);
    tw_job_line(job, line, sizeof line);
    enum tw_section s = tw_section_of(job);
    t->viewed_job = job->job;           /* its buttons act on this job only */
    kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .gap = 8, .align_y = KUI_CENTER) {
        kui_column(ui, KUI_KEY("words"), .width = KUI_GROW, .gap = 2) {
            kui_text(ui, title, KUI_KEY("job-title"), .font = KUI_FONT(KUI_F_TITLE),
                     .width = KUI_GROW);
            kui_text(ui, line, KUI_KEY("job-line"), .width = KUI_GROW,
                     .color = KUI_TOKEN(job->agent != 0 ? KUI_C_AGENT : KUI_C_TEXT_3));
        }
        if (s == TW_HISTORY) {
            if (tw_can_undo(job))
                kui_button(ui, "Undo", KUI_KEY("undo"), .msg = MSG_ASK_UNDO, .width = KUI_FIT,
                           .height = KUI_FIXED(32), .flags = KUI_PERSON_ONLY,
                           .tooltip = "Take this job back; it says what happens first");
            if (tw_has_sums(job))
                kui_button(ui, "Save checksums", KUI_KEY("sums"), .msg = MSG_SAVE_SUMS,
                           .width = KUI_FIT, .height = KUI_FIXED(32), .flags = KUI_PERSON_ONLY,
                           .tooltip = "A b2sum list of every file it read, to check the "
                                      "copies later");
            kui_button(ui, "Remove from history", KUI_KEY("forget"), .msg = MSG_FORGET,
                       .width = KUI_FIT, .height = KUI_FIXED(32), .flags = KUI_PERSON_ONLY,
                       .tooltip = "Its record goes; the files stay as they are");
        } else if (job->state == TX_ASKING) {
            /* An agent's job: only the person answers (TR6). */
            kui_button(ui, "Allow", KUI_KEY("allow"), .msg = MSG_ALLOW, .width = KUI_FIT,
                       .height = KUI_FIXED(32), .flags = KUI_PERSON_ONLY,
                       .tooltip = "Let it run, with your rights, on exactly these paths");
            kui_button(ui, "Deny", KUI_KEY("deny"), .msg = MSG_DENY, .width = KUI_FIT,
                       .height = KUI_FIXED(32), .flags = KUI_PERSON_ONLY,
                       .tooltip = "It won't run; nothing is done");
        } else {
            if (s != TW_WAITING)
                kui_button(ui, job->state == TX_PAUSED ? "Resume" : "Pause", KUI_KEY("pause"),
                           .msg = job->state == TX_PAUSED ? MSG_RESUME : MSG_PAUSE,
                           .width = KUI_FIT, .height = KUI_FIXED(32),
                           .flags = KUI_PERSON_ONLY,
                           .tooltip = "Pause it between two pieces of a file; it goes on "
                                      "where it was");
            kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = MSG_ASK_CANCEL, .width = KUI_FIT,
                       .height = KUI_FIXED(32), .flags = KUI_PERSON_ONLY,
                       .tooltip = "Stop the job; it asks whether what is done stays");
        }
    }
    ask_view(ui, t, job);
    uint64_t total = job->bytes_total, done = job->bytes_done;
    if (total == 0) {
        total = job->items_total;
        done = job->items_done;
    }
    int32_t permille = total > 0 ? (int32_t)(done >= total ? 1000 : done * 1000 / total) : 0;
    kui_progress(ui, KUI_KEY("progress"), .name = "Done", .min = 0, .max = 1000,
                 .value = permille, .width = KUI_GROW, .height = KUI_FIXED(6));
    static char speed[32], left[48], items[64], size[64], a[24], b[24];
    if (job->state == TX_RUNNING && job->bytes_per_s > 0) {
        tw_size_text(job->bytes_per_s, a, sizeof a);
        snprintf(speed, sizeof speed, "%s/s", a);
    } else {
        snprintf(speed, sizeof speed, "\xE2\x80\x94");
    }
    tw_time_left(job, left, sizeof left);
    snprintf(items, sizeof items, "%u of %u", job->items_done, job->items_total);
    tw_size_text(job->bytes_done, a, sizeof a);
    tw_size_text(job->bytes_total, b, sizeof b);
    snprintf(size, sizeof size, "%s of %s", a, b);
    kui_row(ui, KUI_KEY("stats"), .width = KUI_GROW, .gap = 8) {
        card(ui, kui_key("speed"), "Speed", speed);
        card(ui, kui_key("left"), "Time left", left);
        card(ui, kui_key("items"), "Items", items);
        card(ui, kui_key("size"), "Size", size);
    }
    if (job->state == TX_ASKING)
        kui_text(ui, "Nothing has been done yet: an agent asked for this job. It is inside "
                 "the agent's folder grants, and is checked against them again when you "
                 "allow it; it then runs with your rights on exactly these paths.",
                 KUI_KEY("asking"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .color = KUI_TOKEN(KUI_C_AGENT));
    if (job->state == TX_PAUSED && job->text[0] != '\0')
        kui_text(ui, job->text, KUI_KEY("why"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .color = KUI_TOKEN(job->pause_error != 0 ? KUI_C_WARNING : KUI_C_TEXT_2));
    if (t->notice[0] != '\0')
        kui_infobar(ui, kui_key("notice"), t->notice_error ? KUI_C_WARNING : KUI_C_ACCENT,
                    t->notice, MSG_NOTICE_CLOSE);
}

/* The waiting files by reason, each with its decisions for all of them. */
static void groups_view(kui_ui *ui, const struct transfers *t)
{
    static char texts[TJ_REASON_MAX + 1][96];
    static char words[TJ_REASON_MAX + 1][4][32];
    for (uint32_t g = 0; g < t->group_count; g++) {
        const struct tw_group *grp = &t->groups[g];
        tw_group_text(grp, texts[g], sizeof texts[g]);
        if (t->groups_more && g + 1 == t->group_count) {
            size_t n = strlen(texts[g]);
            snprintf(texts[g] + n, sizeof texts[g] - n, " (and more)");
        }
        kui_card(ui, .key = kui_key_n("group", g), .width = KUI_GROW) {
            kui_row(ui, KUI_KEY("in"), .width = KUI_GROW, .gap = 8, .align_y = KUI_CENTER) {
                kui_text(ui, texts[g], KUI_KEY("text"), .width = KUI_GROW,
                         .color = KUI_TOKEN(KUI_C_WARNING));
                const uint8_t *order = tw_decision_order(grp->reason);
                int k = 0;
                for (size_t i = 0; i < TW_DECISIONS; i++) {
                    if (!(grp->allowed & (1u << order[i])))
                        continue;
                    snprintf(words[g][k], sizeof words[g][k], "%s for all",
                             tw_decision_word(order[i]));
                    kui_button(ui, words[g][k], KUI_KEY_N("all", order[i]),
                               .msg = MSG_DECIDE_ALL,
                               .value = (int32_t)((uint32_t)grp->reason << 4 | order[i]),
                               .width = KUI_FIT, .height = KUI_FIXED(BUTTON_H),
                               .flags = KUI_PERSON_ONLY);
                    k++;
                }
            }
        }
    }
}

static void row_buttons(kui_ui *ui, const struct tx_file_record *f)
{
    /* (An item past what a button's value holds can't be named: no
     * buttons, rather than a press that names another file.) */
    if (f->kind == TJ_DIR || f->item > TW_ITEM_VALUE_MAX)
        return;
    struct { const char *word; uint32_t msg; uint8_t what; const char *tip; } b[3];
    int n = 0;
    if (f->state == TJ_WAITING && f->current) {
        b[n++] = (typeof(b[0])){ "Stop", MSG_FILE_ACT, TX_FILE_STOP,
                                 "Stop this file; its partial copy goes. Retry it later." };
        b[n++] = (typeof(b[0])){ "Skip", MSG_FILE_ACT, TX_FILE_SKIP,
                                 "Leave this file out; the others go on" };
    } else if (f->state == TJ_WAITING) {
        b[n++] = (typeof(b[0])){ "Skip", MSG_FILE_ACT, TX_FILE_SKIP,
                                 "Leave this file out; the others go on" };
        if (!f->later)
            b[n++] = (typeof(b[0])){ "Last", MSG_FILE_ACT, TX_FILE_LAST,
                                     "Copy this one after all the others" };
    } else if (f->state == TJ_ASIDE) {
        uint8_t d[TW_ROW_DECISIONS];
        int k = tw_row_decisions(f, d, TW_ROW_DECISIONS);
        for (int i = 0; i < k; i++)
            b[n++] = (typeof(b[0])){ tw_decision_word(d[i]), MSG_DECIDE, d[i], NULL };
    } else if (f->done == (TJ_DONE_SKIPPED | TJ_DONE_BY_YOU)) {
        b[n++] = (typeof(b[0])){ "Undo", MSG_FILE_ACT, TX_FILE_UNDO,
                                 "Take the skip back: it is copied after all" };
    }
    for (int i = 0; i < n; i++)
        kui_button(ui, b[i].word, KUI_KEY_N("act", b[i].msg << 8 | b[i].what), .msg = b[i].msg,
                   .value = (int32_t)(f->item << 4 | b[i].what), .width = KUI_FIT,
                   .height = KUI_FIXED(BUTTON_H), .flags = KUI_PERSON_ONLY,
                   .tooltip = b[i].tip);
}

/* What an ended undo left as it was (TR5), each with where it is and
 * why: the person decides what to do with them. */
static void left_view(kui_ui *ui, const struct transfers *t, const struct tx_job_record *job)
{
    bool check = job->op == TJ_CHECK;
    if ((job->undoes == 0 && !check) || job->items_left == 0 || t->left_job != job->job)
        return;
    static char head[96], more[96], why[TW_LEFT_MAX][64];
    if (check)
        snprintf(head, sizeof head, "Not as the list says: %u", job->items_left);
    else
        snprintf(head, sizeof head, "Left as %s: %u",
                 job->items_left == 1 ? "it was" : "they were", job->items_left);
    kui_card(ui, .key = kui_key("left"), .width = KUI_GROW, .gap = 4) {
        kui_text(ui, head, KUI_KEY("left-title"), .font = KUI_FONT(KUI_F_STRONG),
                 .color = KUI_TOKEN(KUI_C_WARNING));
        for (uint32_t i = 0; i < t->left_count; i++) {
            const struct tx_item_record *it = &t->left[i];
            snprintf(why[i], sizeof why[i], "%s",
                     it->reason == TJ_REASON_DIFFERS     ? "its checksum differs"
                     : check && it->reason == TJ_REASON_GONE ? "missing"
                     : it->reason == TJ_REASON_CHANGED   ? "changed since the job"
                     : it->reason == TJ_REASON_NOT_EMPTY ? "holds things the job didn't make"
                     : it->reason == TJ_REASON_GONE      ? "no longer there"
                     : it->reason == TJ_REASON_CONFLICT  ? "its old name is taken"
                                                         : "couldn't be undone");
            kui_row(ui, KUI_KEY_N("left-row", i), .width = KUI_GROW, .gap = 8) {
                kui_text(ui, it->path, KUI_KEY("path"), .width = KUI_GROW);
                kui_text(ui, why[i], KUI_KEY("why"), .width = KUI_FIXED(COL_STATE + 60),
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
        }
        if (t->left_more) {
            snprintf(more, sizeof more, "And more: transfer show %llu lists them all.",
                     (unsigned long long)job->job);
            kui_text(ui, more, KUI_KEY("left-more"), .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
    }
}

static void files_view(kui_ui *ui, struct transfers *t, const struct tx_job_record *job)
{
    if (tw_section_of(job) == TW_HISTORY || t->rows_ended) {
        static char summary[256];
        int n = snprintf(summary, sizeof summary,
                         "A job that has ended keeps only its summary: %u of %u items done",
                         job->items_done, job->items_total);
        if (job->kept_sources > 0 && n > 0 && (size_t)n < sizeof summary)
            n += snprintf(summary + n, sizeof summary - (size_t)n,
                          "; %u sources kept where they were", job->kept_sources);
        if (job->warnings > 0 && n > 0 && (size_t)n < sizeof summary)
            n += snprintf(summary + n, sizeof summary - (size_t)n,
                          "; times or permissions not kept %u times", job->warnings);
        if (n > 0 && (size_t)n < sizeof summary)
            snprintf(summary + n, sizeof summary - (size_t)n, ".");
        kui_text(ui, summary, KUI_KEY("summary"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .color = KUI_TOKEN(KUI_C_TEXT_2));
        if (job->text[0] != '\0')
            kui_text(ui, job->text, KUI_KEY("summary-why"), .width = KUI_GROW,
                     .flags = KUI_WRAP, .color = KUI_TOKEN(KUI_C_WARNING));
        left_view(ui, t, job);
        return;
    }
    static char aside_label[32];
    if (t->head.aside > 0)
        snprintf(aside_label, sizeof aside_label, "Set aside \xC2\xB7 %u", t->head.aside);
    else
        snprintf(aside_label, sizeof aside_label, "Set aside");
    kui_row(ui, KUI_KEY("files-head"), .width = KUI_GROW, .gap = 8, .align_y = KUI_CENTER) {
        kui_text(ui, "Files", KUI_KEY("files-title"), .font = KUI_FONT(KUI_F_STRONG),
                 .width = KUI_GROW);
        kui_segmented(ui, .key = kui_key("filter"), .name = "Show") {
            const char *labels[] = { "All", "Left to do", aside_label };
            for (int i = 0; i <= TW_FILTER_LAST; i++)
                kui_segment(ui, labels[i], KUI_KEY_N("f", (uint64_t)i),
                            .checked = t->filter == i, .msg = MSG_FILTER_FIRST + (uint32_t)i);
        }
    }
    kui_row(ui, KUI_KEY("heads"), .width = KUI_GROW, .height = KUI_SIZED(KUI_S_HEADER_HEIGHT),
            .pad = { .left = 8, .right = 20 }) {
        kui_header(ui, "Name", KUI_KEY("h-name"), .width = KUI_GROW, .height = KUI_GROW,
                   .flags = KUI_DISABLED);
        kui_header(ui, "Size", KUI_KEY("h-size"), .width = KUI_FIXED(COL_SIZE),
                   .height = KUI_GROW, .flags = KUI_DISABLED, .text_align = KUI_END);
        kui_header(ui, "State", KUI_KEY("h-state"), .width = KUI_FIXED(COL_STATE),
                   .height = KUI_GROW, .flags = KUI_DISABLED, .pad = { .left = 12 });
        kui_header(ui, "", KUI_KEY("h-act"), .width = KUI_FIXED(COL_ACTIONS),
                   .height = KUI_GROW, .flags = KUI_DISABLED);
    }
    kui_separator(ui);
    uint32_t total = t->filter == TX_FILTER_LEFT ? t->head.left
                   : t->filter == TX_FILTER_ASIDE ? t->head.aside : t->head.all;
    if (total == 0) {
        kui_text(ui, t->filter == TX_FILTER_ASIDE ? "Nothing set aside."
                     : t->filter == TX_FILTER_LEFT ? "Nothing left to do." : "No files yet.",
                 KUI_KEY("no-files"), .pad = KUI_EDGES(8), .color = KUI_TOKEN(KUI_C_TEXT_3));
        return;
    }
    struct kui_range in;
    kui_list(ui, in, KUI_KEY("files"), .name = "Files", .count = total, .value = -1,
             .msg = MSG_ROWS, .item_height = ROW_H, .width = KUI_GROW, .height = KUI_GROW) {
        t->want_first = in.first;
        t->want_count = in.count;
        static char sizes[TW_ROWS_MAX][24], states[TW_ROWS_MAX][64];
        for (uint32_t i = in.first; i < in.first + in.count; i++) {
            uint32_t k = (i - in.first) % TW_ROWS_MAX;
            const struct tx_file_record *f = tw_row(t, i);
            /* Keyed by the file (audit 17 N2): the keys, the meaning tree's
             * ids and an agent's hold follow the file as the list moves. A
             * row not read yet has a key of its own kind. */
            kui_item(ui, .key = f != NULL ? kui_key_n("row", f->item) : kui_key_n("wait", i),
                     .value = (int32_t)i, .align_y = KUI_CENTER,
                     .name = f != NULL ? f->name : "...") {
                kui_row(ui, KUI_KEY("cells"), .width = KUI_GROW, .height = KUI_GROW,
                        .align_y = KUI_CENTER, .pad = { .left = 8, .right = 8 }) {
                    /* (The file being copied has its bar; no row colour of
                     * its own: it would fight the selection and high
                     * contrast's text.) */
                    if (f == NULL) {
                        kui_text(ui, "...", KUI_KEY("wait"), .width = KUI_GROW,
                                 .color = KUI_TOKEN(KUI_C_TEXT_3));
                        continue;
                    }
                    kui_text(ui, f->name, KUI_KEY("name"), .width = KUI_GROW,

                             .color = KUI_TOKEN(f->kind == TJ_DIR ? KUI_C_TEXT_2 : KUI_C_TEXT));
                    if (f->kind == TJ_FILE)
                        tw_size_text(f->size, sizes[k], sizeof sizes[k]);
                    else
                        snprintf(sizes[k], sizeof sizes[k], "%s",
                                 f->kind == TJ_DIR ? "folder" : "link");
                    kui_text(ui, sizes[k], KUI_KEY("size"), .width = KUI_FIXED(COL_SIZE),
                             .text_align = KUI_END, .color = KUI_TOKEN(KUI_C_TEXT_2));
                    enum tw_tone tone = tw_file_state(t, f, states[k], sizeof states[k]);
                    enum kui_color_token ink = tone == TW_TONE_GOOD ? KUI_C_GOOD
                                             : tone == TW_TONE_WARN ? KUI_C_WARNING
                                             : tone == TW_TONE_QUIET ? KUI_C_TEXT_3 : KUI_C_TEXT;
                    kui_column(ui, KUI_KEY("state"), .width = KUI_FIXED(COL_STATE), .gap = 3,
                               .pad = { .left = 12 }) {
                        kui_text(ui, states[k], KUI_KEY("words"), .width = KUI_GROW,
 .color = KUI_TOKEN(ink));
                        if (f->current && job->current == f->item && job->current_size > 0)
                            kui_progress(ui, KUI_KEY("bar"), .name = "This file", .min = 0,
                                         .max = 1000,
                                         .value = (int32_t)(job->current_done >= job->current_size
                                                    ? 1000
                                                    : job->current_done * 1000 /
                                                          job->current_size),
                                         .width = KUI_FIXED(COL_STATE - 24),
                                         .height = KUI_FIXED(4));
                    }
                    kui_row(ui, KUI_KEY("acts"), .width = KUI_FIXED(COL_ACTIONS), .gap = 6,
                            .align_y = KUI_CENTER)
                        row_buttons(ui, f);
                }
            }
        }
    }
}

static void main_view(kui_ui *ui, struct transfers *t)
{
    kui_column(ui, KUI_KEY("main"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = KUI_EDGES(16), .gap = 12) {
        if (!t->connected) {
            kui_empty(ui, "Transfers", t->problem, KUI_KEY("offline"), .width = KUI_GROW,
                      .height = KUI_GROW);
            continue;
        }
        const struct tx_job_record *job = tw_chosen(t);
        if (job == NULL) {
            kui_empty(ui, t->count == 0 ? "No transfers" : "Nothing here",
                      "Copies, moves and deletes from Files, the desktop and the transfer "
                      "command show here while they run, and in History after.",
                      KUI_KEY("nothing"), .width = KUI_GROW, .height = KUI_GROW);
            continue;
        }
        head_view(ui, t, job);
        groups_view(ui, t);
        files_view(ui, t, job);
    }
}

void tw_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    struct transfers *t = user;         /* (the same: the view notes the rows in sight) */
    kui_row(ui, KUI_KEY("root"), .width = KUI_GROW, .height = KUI_GROW,
            .background = KUI_TOKEN(KUI_C_WINDOW)) {
        side_view(ui, t);
        main_view(ui, t);
    }
}

/* Check a folder (TR5 step 4): the system's Open dialog for a b2sum
 * list; its folder is checked against it. */
static void ask_check(struct transfers *t, kui_app *app)
{
    if (app == NULL || t->check_request != 0)
        return;
    int req = kui_choose(app, MSG_CHOOSER, WM_CHOOSE_OPEN, NULL, NULL, "b2sum");
    if (req < 0) {
        tw_notice(t, true, req == -ENOSYS ? "There is no desktop to choose a list with."
                                          : "The Open dialog can't open: %s.", error_name(req));
        return;
    }
    t->check_request = (uint32_t)req;
}

static void check_chosen(struct transfers *t, const struct kui_msg *m)
{
    t->check_request = 0;
    if (m->value >= 0 && m->value <= INT32_MAX)
        handle_close((int)m->value);    /* transferk reads it itself */
    if (m->value < 0) {
        if (m->value != -ECANCELED)
            tw_notice(t, true, "The Open dialog failed: %s.", error_name((int)m->value));
        return;
    }
    char path[TJ_PATH_MAX];
    if (m->text == NULL || m->text_len == 0 || m->text_len >= sizeof path ||
        memchr(m->text, '\0', m->text_len) != NULL) {
        tw_notice(t, true, "Check a folder: the list's path is too long.");
        return;
    }
    memcpy(path, m->text, m->text_len);
    path[m->text_len] = '\0';
    tw_check(t, path);
}

/* Save checksums (TR5): the system's Save dialog, in the job's
 * destination, "<title>.b2sum" suggested. */
static void ask_save(struct transfers *t, kui_app *app)
{
    const struct tx_job_record *job = tw_chosen(t);
    if (job == NULL || app == NULL || t->save_request != 0)
        return;
    char name[96], start[TJ_PATH_MAX];
    tw_sums_name(job, name, sizeof name);
    int n = snprintf(start, sizeof start, "%s%s%s", job->dest,
                     strcmp(job->dest, "/") == 0 ? "" : "/", name);
    int req = kui_choose(app, MSG_CHOOSER, WM_CHOOSE_SAVE,
                         n > 0 && (size_t)n < sizeof start ? start : NULL, name, "b2sum");
    if (req < 0) {
        tw_notice(t, true, req == -ENOSYS ? "There is no desktop to save a file with."
                                          : "The Save dialog can't open: %s.", error_name(req));
        return;
    }
    t->save_request = (uint32_t)req;
    t->save_job = job->job;
}

static int write_handle(void *ctx, const void *data, size_t size)
{
    int handle = *(int *)ctx;
    const char *p = data;
    while (size > 0) {
        long w = file_write(handle, p, size);
        if (w <= 0)
            return w < 0 ? (int)w : -EIO;
        p += w;
        size -= (size_t)w;
    }
    return 0;
}

static void save_chosen(struct transfers *t, kui_app *app, const struct kui_msg *m)
{
    int handle = m->value >= 0 && m->value <= INT32_MAX ? (int)m->value : -1;
    int status = m->value < 0 ? (int)m->value : 0;
    if (t->save_request == 0 || (uint64_t)m->last != t->save_request) {
        if (handle >= 0)
            handle_close(handle);       /* not one we asked for */
        return;
    }
    if (status == 0 && (m->text == NULL || m->text_len == 0 ||
                        m->text_len >= sizeof t->save_path ||
                        memchr(m->text, '\0', m->text_len) != NULL)) {
        status = -ENAMETOOLONG;
        if (handle >= 0)
            handle_close(handle);
        handle = -1;
    }
    if (status != 0 || handle < 0) {
        t->save_request = 0;
        if (status != -ECANCELED)
            tw_notice(t, true, "The Save dialog failed: %s.",
                      error_name(status != 0 ? status : -EBADF));
        return;
    }
    memcpy(t->save_path, m->text, m->text_len);
    t->save_path[m->text_len] = '\0';
    /* The list into the temporary file given, closed, then put in place;
     * thrown away if anything failed (the old file stays whole). */
    int lines = tw_write_sums(t, t->save_job, write_handle, &handle);
    handle_close(handle);
    int finish = app != NULL ? kui_save_finish(app, t->save_request, lines > 0) : 0;
    if (lines <= 0 || finish < 0) {
        t->save_request = 0;
        if (lines != -ENOENT && (lines < 0 || finish < 0) && !t->notice_error)
            tw_notice(t, true, "The checksums couldn't be saved: %s. Nothing was changed.",
                      error_name(lines < 0 ? lines : finish));
        return;
    }
    t->save_lines = lines;
}

static void save_done(struct transfers *t, const struct kui_msg *m)
{
    if (t->save_request == 0 || (uint64_t)m->last != t->save_request)
        return;
    t->save_request = 0;
    if (m->value < 0)
        tw_notice(t, true, "The checksums couldn't be saved: %s. Nothing was changed.",
                  error_name((int)m->value));
    else
        tw_notice(t, false, "Checksums of %d file%s saved in %s. b2sum -c checks them.",
                  t->save_lines, t->save_lines == 1 ? "" : "s", t->save_path);
}

/* The messages that change a job or a file: the person's alone (their
 * controls are KUI_PERSON_ONLY; checked again here), and the job ones
 * only for the job the window showed (audit 17 L2). */
static bool changes_something(uint32_t msg)
{
    switch (msg) {
    case MSG_PAUSE: case MSG_RESUME: case MSG_CANCEL: case MSG_FORGET: case MSG_FILE_ACT:
    case MSG_DECIDE: case MSG_DECIDE_ALL: case MSG_ASK_CANCEL: case MSG_CANCEL_REMOVE:
    case MSG_ASK_UNDO: case MSG_UNDO: case MSG_SAVE_SUMS: case MSG_CHECK: case MSG_ALLOW:
    case MSG_DENY:
        return true;
    default:
        return false;
    }
}

static const char *job_button_word(uint32_t msg)
{
    switch (msg) {
    case MSG_PAUSE:         return "Pause";
    case MSG_RESUME:        return "Resume";
    case MSG_FORGET:        return "Remove from history";
    case MSG_ASK_CANCEL:    return "Cancel";
    case MSG_ASK_UNDO:      return "Undo";
    case MSG_SAVE_SUMS:     return "Save checksums";
    case MSG_ALLOW:         return "Allow";
    case MSG_DENY:          return "Deny";
    default:                return NULL;    /* not a job button, or asked_about's */
    }
}

void tw_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct transfers *t = state;
    uint32_t item = (uint32_t)(m->value >> 4);
    uint8_t what = (uint8_t)(m->value & 15);
    if (changes_something(m->msg) && m->source != KUI_SOURCE_PERSON) {
        tw_notice(t, true, "Only the person can change a transfer: an agent's press was "
                           "refused.");
        return;
    }
    const char *word = job_button_word(m->msg);
    if (word != NULL && !tw_pressed_on_shown(t, word))
        return;
    if (m->msg >= MSG_SECTION_FIRST && m->msg < MSG_SECTION_FIRST + TW_SECTIONS) {
        tw_choose_section(t, (enum tw_section)(m->msg - MSG_SECTION_FIRST));
        tw_tick(t, true);
        return;
    }
    if (m->msg >= MSG_FILTER_FIRST && m->msg <= MSG_FILTER_FIRST + TW_FILTER_LAST) {
        tw_set_filter(t, (uint8_t)(m->msg - MSG_FILTER_FIRST));
        tw_tick(t, true);
        return;
    }
    if (m->msg >= MSG_JOB_FIRST && m->msg <= MSG_JOB_LAST) {
        const struct tx_job_record *job =
            tw_section_job(t, t->section, m->msg - MSG_JOB_FIRST);
        if (job != NULL) {
            tw_choose_job(t, job->job);
            tw_tick(t, true);
        }
        return;
    }
    switch (m->msg) {
    case MSG_PAUSE:        tw_pause_resume(t, false); break;
    case MSG_RESUME:       tw_pause_resume(t, true); break;
    case MSG_CANCEL:       tw_cancel(t); break;
    case MSG_ALLOW:        tw_answer(t, true); break;
    case MSG_DENY:         tw_answer(t, false); break;
    case MSG_ASK_CANCEL:   tw_ask(t, TW_ASK_CANCEL); break;
    case MSG_CANCEL_REMOVE: tw_cancel_remove(t); break;
    case MSG_ASK_UNDO:     tw_ask(t, TW_ASK_UNDO); break;
    case MSG_UNDO:         tw_undo(t); break;
    case MSG_ASK_CLOSE:    tw_ask(t, TW_ASK_NONE); break;
    case MSG_SAVE_SUMS:    ask_save(t, app); break;
    case MSG_CHECK:        ask_check(t, app); break;
    case MSG_CHOOSER:
        if (m->what == KUI_WHAT_CHOSEN && t->check_request != 0 &&
            (uint64_t)m->last == t->check_request)
            check_chosen(t, m);
        else if (m->what == KUI_WHAT_CHOSEN)
            save_chosen(t, app, m);
        else if (m->what == KUI_WHAT_SAVED)
            save_done(t, m);
        break;
    case MSG_FORGET:       tw_forget(t); break;
    case MSG_FILE_ACT:     tw_file_act(t, item, what); break;
    case MSG_DECIDE:       tw_decide(t, item, what); break;
    case MSG_DECIDE_ALL:
        if (item <= TJ_REASON_MAX)          /* (never cut to another reason) */
            tw_decide_all(t, (uint8_t)item, what);
        break;
    case MSG_NOTICE_CLOSE: t->notice[0] = '\0'; break;
    case MSG_SERVICE:
        tw_tick(t, false);
        if (t->app != NULL && t->watch_handle >= 0)
            kui_watch(t->app, t->watch_handle, MSG_SERVICE);    /* wait again */
        break;
    case MSG_TICK: {
        int before = t->watch_handle;
        tw_tick(t, false);
        if (t->app != NULL && t->watch_handle >= 0 && t->watch_handle != before)
            kui_watch(t->app, t->watch_handle, MSG_SERVICE);    /* (re)connected */
        break;
    }
    case MSG_CLOSE:
        if (t->app != NULL)
            kui_quit(t->app, 0);
        break;
    default:
        break;
    }
}

/*
 * selftest.c - `transfers --selftest`: the Transfers window against a fake
 * transferk (no service, no disk), in the kernel's tests
 * (the_transfers_window_passes_its_selftest).
 *
 * What is checked:
 *   - the words: sizes, job titles and lines, time left, each file state
 *     ("Copying · 41%", "Last in the queue", "Stopped by you", "Skipped by
 *     you", "Copied, verified"...), the groups;
 *   - the model: a service that is starting, then there; jobs sorted into
 *     sections; the chosen job followed when it moves to History; the
 *     filter; rows read for the part of the list in sight; groups counted
 *     by reason; a lost service and the reconnect;
 *   - the buttons, through kui_act as a person and as an agent: Stop,
 *     Skip, Last, Undo, Retry and "Skip for all" reach the service with the
 *     right file; an agent is refused by kui (KUI_PERSON_ONLY) before
 *     anything is sent; a refusal shows the service's words and rule;
 *   - the golden pictures: a running job with every kind of file row, at
 *     100%, light, 150% and high contrast; a job with files set aside;
 *     the service not reachable.
 */
#include "transfers.h"
#include "golden.h"
#include "gfx/system.h"
#include "transfer/sumlist.h"

static int checks, failures;

#define CHECK(c) do {                                                           \
    checks++;                                                                   \
    if (!(c)) {                                                                 \
        failures++;                                                             \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                     \
    }                                                                           \
} while (0)
#define CHECK_STR(got, want) do {                                               \
    checks++;                                                                   \
    if (strcmp((got), (want)) != 0) {                                           \
        failures++;                                                             \
        printf("FAIL %s:%d: \"%s\", expected \"%s\"\n", __FILE__, __LINE__,     \
               (got), (want));                                                  \
    }                                                                           \
} while (0)

/* ------------------------------------------------------------- the fake -- */

#define FAKE_FILES 400

static struct fake {
    int      connect_err;               /* what connect answers            */
    int      connects, disconnects;
    int      poll_answer;               /* events, or < 0: the port went   */
    uint64_t now;
    struct tx_job_record jobs[6];
    uint32_t count;
    struct tx_file_record files[FAKE_FILES];      /* of jobs[0]            */
    uint32_t files_count;
    int      lists, files_calls, items_calls;
    uint32_t last_from;
    uint8_t  last_filter;
    /* The last button that reached the service. */
    uint16_t control_type;
    uint64_t act_job;
    uint32_t act_item;
    uint8_t  act_action, act_decision, act_reason;
    int      acts;
    int      refuse;                    /* the next button: this error      */
    uint8_t  refuse_rule;
    /* TR5: the checksums (two a page) and what an undo left. */
    uint32_t sums_count;
    int      left_calls, sums_calls;
    /* TR5 step 4: a check asked for; f_left answers as a check's. */
    int      check_calls, check_err;
    char     check_list[TJ_PATH_MAX], check_folder[TJ_PATH_MAX];
    bool     left_check;
} fake;

static void fake_reset(void)
{
    memset(&fake, 0, sizeof fake);
    fake.now = 1000;
}

static bool passes(const struct tx_file_record *f, uint8_t filter)
{
    if (filter == TX_FILTER_LEFT)
        return f->state != TJ_DONE;
    if (filter == TX_FILTER_ASIDE)
        return f->state == TJ_ASIDE;
    return true;
}

static int f_connect(void *user, int *watch_handle)
{
    (void)user;
    fake.connects++;
    if (fake.connect_err < 0)
        return fake.connect_err;
    *watch_handle = 7;
    return 0;
}

static void f_disconnect(void *user)
{
    (void)user;
    fake.disconnects++;
}

static int f_poll(void *user)
{
    (void)user;
    return fake.poll_answer;
}

static int f_list(void *user, struct tx_job_record **jobs, uint32_t *count,
                  struct tx_reply *reply)
{
    (void)user;
    memset(reply, 0, sizeof *reply);
    fake.lists++;
    *jobs = malloc(sizeof fake.jobs);
    if (*jobs == NULL)
        return -ENOMEM;
    memcpy(*jobs, fake.jobs, sizeof fake.jobs);
    *count = fake.count;
    return 0;
}

static int f_files(void *user, uint64_t job, uint32_t from, uint8_t filter,
                   struct tx_files_head *head, struct tx_file_record **files, uint32_t *next,
                   struct tx_reply *reply)
{
    (void)user;
    memset(reply, 0, sizeof *reply);
    memset(head, 0, sizeof *head);
    fake.files_calls++;
    fake.last_from = from;
    fake.last_filter = filter;
    *next = 0;
    *files = NULL;
    if (job != fake.jobs[0].job) {
        reply->rule = TX_RULE_NOT_NOW;
        return -EINVAL;                 /* (only the first job has files) */
    }
    *files = malloc(TX_FILES_PER_CALL * sizeof **files);
    if (*files == NULL)
        return -ENOMEM;
    uint32_t row = 0;
    for (uint32_t i = 0; i < fake.files_count; i++) {
        const struct tx_file_record *f = &fake.files[i];
        head->all++;
        head->left += f->state != TJ_DONE;
        head->aside += f->state == TJ_ASIDE;
        if (!passes(f, filter) || row++ < from)
            continue;
        if (head->count == TX_FILES_PER_CALL) {
            if (*next == 0)
                *next = row - 1;
            continue;
        }
        (*files)[head->count++] = *f;
    }
    return 0;
}

static int f_items(void *user, uint64_t job, uint32_t from, struct tx_item_record **items,
                   uint32_t *count, uint32_t *next, struct tx_reply *reply)
{
    (void)user;
    (void)job;
    memset(reply, 0, sizeof *reply);
    fake.items_calls++;
    *count = 0;
    *next = 0;
    *items = malloc(FAKE_FILES * sizeof **items);
    if (*items == NULL)
        return -ENOMEM;
    for (uint32_t i = from; i < fake.files_count; i++)
        if (fake.files[i].state == TJ_ASIDE)
            (*items)[(*count)++] = (struct tx_item_record){
                .item = fake.files[i].item, .reason = fake.files[i].reason,
                .kind = fake.files[i].kind };
    return 0;
}

static int button(struct tx_reply *reply)
{
    memset(reply, 0, sizeof *reply);
    fake.acts++;
    if (fake.refuse < 0) {
        int err = fake.refuse;
        reply->rule = fake.refuse_rule;
        snprintf(reply->text, sizeof reply->text, "That file is already copied.");
        fake.refuse = 0;
        return err;
    }
    return 0;
}

static int f_control(void *user, uint16_t type, uint64_t job, struct tx_reply *reply)
{
    (void)user;
    fake.control_type = type;
    fake.act_job = job;
    return button(reply);
}

static int f_decide(void *user, uint64_t job, uint32_t item, uint8_t decision,
                    struct tx_reply *reply)
{
    (void)user;
    fake.act_job = job;
    fake.act_item = item;
    fake.act_decision = decision;
    return button(reply);
}

static int f_decide_all(void *user, uint64_t job, uint8_t reason, uint8_t decision,
                        struct tx_reply *reply)
{
    (void)user;
    fake.act_job = job;
    fake.act_reason = reason;
    fake.act_decision = decision;
    return button(reply);
}

static int f_file_act(void *user, uint64_t job, uint32_t item, uint8_t action,
                      struct tx_reply *reply)
{
    (void)user;
    fake.act_job = job;
    fake.act_item = item;
    fake.act_action = action;
    return button(reply);
}

static int f_sums(void *user, uint64_t job, uint32_t from, struct tx_sum_record **sums,
                  uint32_t *count, uint32_t *next, struct tx_reply *reply)
{
    (void)user;
    (void)job;
    memset(reply, 0, sizeof *reply);
    fake.sums_calls++;
    *count = 0;
    *next = 0;
    *sums = calloc(2, sizeof **sums);
    if (*sums == NULL)
        return -ENOMEM;
    for (uint32_t i = from; i < fake.sums_count && *count < 2; i++) {
        struct tx_sum_record *s = &(*sums)[(*count)++];
        s->item = i;
        memset(s->sum, (int)(0x10 + i), sizeof s->sum);
        snprintf(s->path, sizeof s->path, "Photos/%u.jpg", i);
        *next = i + 1 < fake.sums_count ? i + 1 : 0;
    }
    return 0;
}

static int f_left(void *user, uint64_t job, uint32_t from, struct tx_item_record **items,
                  uint32_t *count, uint32_t *next, struct tx_reply *reply)
{
    (void)user;
    (void)job;
    (void)from;
    memset(reply, 0, sizeof *reply);
    fake.left_calls++;
    *next = 0;
    *count = 2;
    *items = calloc(2, sizeof **items);
    if (*items == NULL)
        return -ENOMEM;
    (*items)[0] = (struct tx_item_record){ .item = 3, .reason = fake.left_check
                                                                    ? TJ_REASON_DIFFERS
                                                                    : TJ_REASON_CHANGED,
                                           .kind = TJ_FILE };
    strlcpy((*items)[0].path, "/disk/usb0/Photos/beach.jpg", sizeof (*items)[0].path);
    (*items)[1] = (struct tx_item_record){ .item = 1, .reason = TJ_REASON_NOT_EMPTY,
                                           .kind = TJ_DIR };
    strlcpy((*items)[1].path, "/disk/usb0/Photos", sizeof (*items)[1].path);
    return 0;
}

static int f_check(void *user, const char *list, const char *folder, uint64_t *job,
                   struct tx_reply *reply)
{
    (void)user;
    memset(reply, 0, sizeof *reply);
    fake.check_calls++;
    strlcpy(fake.check_list, list, sizeof fake.check_list);
    strlcpy(fake.check_folder, folder, sizeof fake.check_folder);
    if (fake.check_err != 0) {
        reply->rule = TX_RULE_BAD_PATH;
        strlcpy(reply->text, "The list isn't a clean, whole path.", sizeof reply->text);
        return fake.check_err;
    }
    *job = 31;
    return 0;
}

static uint64_t f_now(void *user)
{
    (void)user;
    return fake.now;
}

static const struct tw_io fake_io = {
    .connect = f_connect, .disconnect = f_disconnect, .poll = f_poll, .list = f_list,
    .files = f_files, .items = f_items, .control = f_control, .decide = f_decide,
    .decide_all = f_decide_all, .file_act = f_file_act, .sums = f_sums, .left = f_left,
    .check = f_check, .now_ms = f_now,
};

/* ------------------------------------------------------------ the world -- */

static void add_file(uint32_t item, const char *name, uint8_t kind, uint64_t size,
                     uint8_t state)
{
    struct tx_file_record *f = &fake.files[fake.files_count++];
    memset(f, 0, sizeof *f);
    f->item = item;
    f->kind = kind;
    f->size = size;
    f->state = state;
    strlcpy(f->name, name, sizeof f->name);
}

/* One copy running (photos, 12 rows of every kind), one waiting for the
 * person, one queued, one finished. */
static void world(void)
{
    fake_reset();
    struct tx_job_record *j = &fake.jobs[0];
    j->job = 11;
    j->op = TJ_COPY;
    j->state = TX_RUNNING;
    j->flags = TJ_VERIFY;
    j->items_total = 12;
    j->items_done = 4;
    j->items_aside = 2;
    j->bytes_total = 2400000000ull;
    j->bytes_done = 1000000000ull;
    j->bytes_per_s = 120000000ull;
    strlcpy(j->title, "Photos 2026", sizeof j->title);
    strlcpy(j->dest, "/disk/usb0/Backup", sizeof j->dest);
    j->current = 5;
    j->current_size = 400000000ull;
    j->current_done = 164000000ull;
    add_file(1, "Photos 2026", TJ_DIR, 0, TJ_DONE);
    fake.files[0].done = TJ_DONE_CREATED;
    add_file(2, "beach.jpg", TJ_FILE, 4200000, TJ_DONE);
    fake.files[1].done = TJ_DONE_CREATED;
    add_file(3, "harbour.jpg", TJ_FILE, 3900000, TJ_DONE);
    fake.files[2].done = TJ_DONE_CREATED;
    add_file(4, "notes.txt", TJ_FILE, 1200, TJ_DONE);
    fake.files[3].done = TJ_DONE_SKIPPED | TJ_DONE_BY_YOU;
    add_file(5, "holiday.mov", TJ_FILE, 400000000ull, TJ_WAITING);
    fake.files[4].current = 1;
    add_file(6, "party.mov", TJ_FILE, 610000000ull, TJ_ASIDE);
    fake.files[5].reason = TJ_REASON_STOPPED;
    add_file(7, "sunset.jpg", TJ_FILE, 5100000, TJ_ASIDE);
    fake.files[6].reason = TJ_REASON_CONFLICT;
    add_file(8, "garden.jpg", TJ_FILE, 4700000, TJ_WAITING);
    add_file(9, "big.iso", TJ_FILE, 1300000000ull, TJ_WAITING);
    fake.files[8].later = 1;
    add_file(10, "city.jpg", TJ_FILE, 3300000, TJ_WAITING);
    add_file(11, "link-to-beach", TJ_LINK, 0, TJ_WAITING);
    add_file(12, "zoo.jpg", TJ_FILE, 2800000, TJ_WAITING);

    j = &fake.jobs[1];
    j->job = 12;
    j->op = TJ_MOVE;
    j->state = TX_WAITING;
    j->items_total = 3;
    j->items_done = 2;
    j->items_aside = 1;
    strlcpy(j->title, "Report.docx", sizeof j->title);
    strlcpy(j->dest, "/home/user/Documents", sizeof j->dest);
    j = &fake.jobs[2];
    j->job = 13;
    j->op = TJ_COPY;
    j->state = TX_QUEUED;
    j->items_total = 40;
    strlcpy(j->title, "Music", sizeof j->title);
    strlcpy(j->dest, "/disk/usb0", sizeof j->dest);
    j = &fake.jobs[3];
    j->job = 9;
    j->op = TJ_DELETE;
    j->state = TX_FINISHED;
    j->items_total = 7;
    j->items_done = 7;
    j->agent = 3;
    strlcpy(j->title, "Old downloads", sizeof j->title);
    fake.count = 4;
}

/* ------------------------------------------------------------ the words -- */

static void test_words(void)
{
    char s[128];
    tw_size_text(0, s, sizeof s);
    CHECK_STR(s, "0 bytes");
    tw_size_text(1, s, sizeof s);
    CHECK_STR(s, "1 byte");
    tw_size_text(999, s, sizeof s);
    CHECK_STR(s, "999 bytes");
    tw_size_text(1200, s, sizeof s);
    CHECK_STR(s, "1.2 KB");
    tw_size_text(4200000, s, sizeof s);
    CHECK_STR(s, "4.2 MB");
    tw_size_text(12500000, s, sizeof s);
    CHECK_STR(s, "13 MB");
    tw_size_text(2000000000ull, s, sizeof s);
    CHECK_STR(s, "2 GB");
    tw_size_text(UINT64_MAX, s, sizeof s);          /* no overflow */
    CHECK(strstr(s, "TB") != NULL);

    world();
    static struct transfers t;
    tw_init(&t, &fake_io);
    tw_job_title(&fake.jobs[0], s, sizeof s);
    CHECK_STR(s, "Copying 12 items");
    tw_job_title(&fake.jobs[1], s, sizeof s);
    CHECK_STR(s, "1 file waits for you");
    tw_job_title(&fake.jobs[2], s, sizeof s);
    CHECK_STR(s, "Waiting to copy 40 items");
    tw_job_title(&fake.jobs[3], s, sizeof s);
    CHECK_STR(s, "Deleted 7 items");
    tw_job_line(&fake.jobs[0], s, sizeof s);
    CHECK_STR(s, "From Photos 2026 to /disk/usb0/Backup \xC2\xB7 verify on");
    tw_job_line(&fake.jobs[3], s, sizeof s);
    CHECK_STR(s, "Old downloads \xC2\xB7 asked by an agent");
    tw_time_left(&fake.jobs[0], s, sizeof s);
    CHECK_STR(s, "about 12 s");
    struct tx_job_record slow = fake.jobs[0];
    slow.bytes_per_s = 1000000;
    tw_time_left(&slow, s, sizeof s);
    CHECK_STR(s, "about 23 min");
    slow.bytes_per_s = 0;
    tw_time_left(&slow, s, sizeof s);
    CHECK_STR(s, "working it out");
    tw_job_status(&fake.jobs[0], s, sizeof s);
    CHECK_STR(s, "41%");

    /* Each file's state, with the job chosen. */
    CHECK(tw_tick(&t, true));
    CHECK(t.chosen == 11);
    static const struct { uint32_t i; const char *words; enum tw_tone tone; } want[] = {
        { 1, "Copied, verified", TW_TONE_GOOD }, { 3, "Skipped by you", TW_TONE_QUIET },
        { 4, "Copying \xC2\xB7 41%", TW_TONE_PLAIN }, { 5, "Stopped by you", TW_TONE_WARN },
        { 6, "Set aside: same name there", TW_TONE_WARN },
        { 7, "In the queue", TW_TONE_QUIET }, { 8, "Last in the queue", TW_TONE_QUIET },
        { 0, "Merged", TW_TONE_GOOD },
    };
    fake.files[0].done = TJ_DONE_MERGED;
    for (size_t k = 0; k < sizeof want / sizeof want[0]; k++) {
        enum tw_tone tone = tw_file_state(&t, &fake.files[want[k].i], s, sizeof s);
        CHECK_STR(s, want[k].words);
        CHECK(tone == want[k].tone);
    }
    /* The rows' decisions: a stopped file offers Retry and Skip; a
     * conflict Keep both and Replace first. */
    uint8_t d[4];
    int n = tw_row_decisions(&fake.files[5], d, 4);
    CHECK(n == 2 && d[0] == TJ_DECIDE_RETRY && d[1] == TJ_DECIDE_SKIP);
    n = tw_row_decisions(&fake.files[6], d, 2);
    CHECK(n == 2 && d[0] == TJ_DECIDE_KEEP_BOTH && d[1] == TJ_DECIDE_REPLACE);
    CHECK(tw_row_decisions(&fake.files[7], d, 4) == 0);
    struct tw_group g = { TJ_REASON_CONFLICT, TJ_FILE, 1240 };
    tw_group_text(&g, s, sizeof s);
    CHECK_STR(s, "1,240 files have the same name there");
    g = (struct tw_group){ TJ_REASON_STOPPED, TJ_FILE, 1 };
    tw_group_text(&g, s, sizeof s);
    CHECK_STR(s, "1 file stopped by you");
    tw_free(&t);
}

/* ------------------------------------------------------------ the model -- */

static void test_model(void)
{
    world();
    static struct transfers t;
    fake.connect_err = -EAGAIN;
    tw_init(&t, &fake_io);
    CHECK(tw_tick(&t, false));
    CHECK(!t.connected && strstr(t.problem, "starting") != NULL);
    CHECK(!tw_tick(&t, false));                     /* not again before 2 s */
    CHECK(fake.connects == 1);
    fake.now += TW_RECONNECT_MS;
    fake.connect_err = 0;
    CHECK(tw_tick(&t, false));
    CHECK(t.connected && t.watch_handle == 7 && t.problem[0] == '\0');
    CHECK(fake.connects == 2 && fake.lists == 1);
    /* Sections */
    CHECK(tw_section_count(&t, TW_RUNNING) == 1 && tw_section_count(&t, TW_WAITING) == 1 &&
          tw_section_count(&t, TW_QUEUED) == 1 && tw_section_count(&t, TW_HISTORY) == 1);
    CHECK(t.section == TW_RUNNING && t.chosen == 11);
    CHECK(t.head.all == 12 && t.head.left == 8 && t.head.aside == 2 && t.rows_count == 12);
    /* The groups: one stopped, one conflict. */
    CHECK(t.group_count == 2 && t.groups[0].reason == TJ_REASON_STOPPED &&
          t.groups[1].reason == TJ_REASON_CONFLICT && !t.groups_more);
    /* Throttled: nothing is read again before the tick... */
    int lists = fake.lists;
    fake.now += 10;
    CHECK(!tw_tick(&t, false) && fake.lists == lists);
    /* ... unless the service said something (and a tick passed). */
    fake.poll_answer = 1;
    CHECK(!tw_tick(&t, false));
    fake.now += TW_TICK_MS;
    CHECK(tw_tick(&t, false) && fake.lists == lists + 1);
    fake.poll_answer = 0;
    /* The filter */
    tw_set_filter(&t, TX_FILTER_ASIDE);
    CHECK(tw_tick(&t, true) && fake.last_filter == TX_FILTER_ASIDE && t.rows_count == 2);
    CHECK(tw_row(&t, 0)->item == 6 && tw_row(&t, 1)->item == 7 && tw_row(&t, 2) == NULL);
    tw_set_filter(&t, 9);                           /* no such filter: ignored */
    CHECK(t.filter == TX_FILTER_ASIDE);
    tw_set_filter(&t, TX_FILTER_TOPS);              /* Files' Undo filter: not here */
    CHECK(t.filter == TX_FILTER_ASIDE);
    tw_set_filter(&t, TX_FILTER_ALL);
    /* The rows in sight: a long list read from the first row in sight. */
    while (fake.files_count < FAKE_FILES)
        add_file(100 + fake.files_count, "more.jpg", TJ_FILE, 100, TJ_WAITING);
    tw_tick(&t, true);
    CHECK(t.head.all == FAKE_FILES && t.rows_count == TX_FILES_PER_CALL && t.rows_first == 0);
    t.want_first = 300;
    CHECK(tw_tick(&t, false));                      /* read now: moved */
    CHECK(fake.last_from == 300 && t.rows_first == 300 && t.rows_count == FAKE_FILES - 300);
    CHECK(tw_row(&t, 299) == NULL && tw_row(&t, 300) != NULL);
    /* Files done under "Left to do": the list got shorter than where we
     * were, so it is read from the top. */
    tw_set_filter(&t, TX_FILTER_LEFT);
    t.want_first = 395;
    for (uint32_t i = 12; i < FAKE_FILES; i++)
        fake.files[i].state = TJ_DONE;
    tw_tick(&t, true);
    CHECK(t.want_first == 0 && t.rows_first == 0 && t.rows_count == 8);
    fake.files_count = 12;
    tw_set_filter(&t, TX_FILTER_ALL);
    /* Choosing: another section's job; then the chosen job moves to
     * History and stays chosen (followed). */
    tw_choose_section(&t, TW_QUEUED);
    CHECK(t.chosen == 13 && t.rows_count == 0);
    tw_tick(&t, true);
    CHECK(t.rows_ended);                            /* (the fake: not now) */
    tw_choose_job(&t, 11);
    CHECK(t.section == TW_RUNNING);
    fake.jobs[0].state = TX_FINISHED;
    tw_tick(&t, true);
    CHECK(t.chosen == 11 && t.section == TW_HISTORY);
    /* Forgotten: the section's first job is chosen. */
    fake.jobs[0] = fake.jobs[3];
    fake.count = 3;
    tw_tick(&t, true);
    CHECK(t.section == TW_HISTORY && t.chosen == 9);
    /* A refusal: its words and its rule. */
    fake.refuse = -EPERM;
    fake.refuse_rule = TX_RULE_NOT_YOURS;
    CHECK(tw_forget(&t) == -EPERM);
    CHECK(t.notice_error && strstr(t.notice, "already copied") != NULL &&
          strstr(t.notice, "rule: not yours") != NULL);
    CHECK(tw_forget(&t) == 0 && t.notice[0] == '\0' && fake.control_type == TX_FORGET &&
          fake.act_job == 9);
    /* The service goes: everything shown is forgotten, then it comes back. */
    fake.poll_answer = -EPIPE;
    tw_tick(&t, true);
    CHECK(!t.connected && t.count == 0 && fake.disconnects == 1 &&
          strstr(t.problem, "stopped") != NULL);
    fake.poll_answer = 0;
    fake.now += TW_RECONNECT_MS;
    CHECK(tw_tick(&t, false) && t.connected && t.count == 3);
    tw_free(&t);
    CHECK(fake.disconnects == 2);
}

/* ----------------------------------------------------------- the window -- */

static kui_id id_of(const char *const *keys, int n)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    for (int i = 0; i < n; i++)
        id = kui_child_id(id, kui_key(keys[i]));
    return id;
}

/* A file row's button: the file's item (the rows are keyed by item,
 * audit 17 N2), message and what. */
static kui_id row_button(uint32_t item, uint32_t msg, uint8_t what)
{
    static const char *const list[] = { "root", "main", "files" };
    kui_id id = id_of(list, 3);
    id = kui_child_id(id, kui_key_n("row", item));
    id = kui_child_id(id, kui_key("cells"));
    id = kui_child_id(id, kui_key("acts"));
    return kui_child_id(id, kui_key_n("act", msg << 8 | what));
}

static void step(kui_app *a)
{
    /* A message update ignores, so the next frame is described even when
     * the test changed the state itself (tw_choose_job, tw_tick): kui
     * describes a frame only after an update. */
    struct kui_msg nothing = { .size = sizeof nothing, .msg = 0 };
    kui_app_deliver(a, &nothing);
    struct kui_event none = { .size = sizeof none };
    fake.now += TW_TICK_MS;
    kui_app_tick(a, fake.now);
    kui_app_event(a, &none);
    kui_app_frame(a, 960, 1000);        /* (tall: every row in sight) */
}

static void test_window(void)
{
    world();
    static struct transfers t;
    tw_init(&t, &fake_io);
    struct kui_app_def def = { .size = sizeof def, .state = &t, .user = &t, .view = tw_view,
                               .update = tw_update };
    kui_app *a = NULL;
    CHECK(kui_app_create(&def, &a) == 0);
    if (a == NULL)
        return;
    tw_tick(&t, true);
    kui_app_frame(a, 960, 1000);
    step(a);
    kui_ui *ui = kui_app_ui(a);
    int rc;
    CHECK(t.want_count > 0 && t.want_first == 0);
    char meaning[16384];
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(strstr(meaning, "Copying 12 items") != NULL);
    CHECK(strstr(meaning, "Stopped by you") != NULL);
    /* Stop the file being copied (row 4: item 5) */
    CHECK(kui_act(ui, row_button(5, MSG_FILE_ACT, TX_FILE_STOP), KUI_ACT_PRESS,
                  KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.act_item == 5 && fake.act_action == TX_FILE_STOP && fake.act_job == 11);
    /* Last for a waiting file (row 7: garden.jpg, item 8) */
    CHECK(kui_act(ui, row_button(8, MSG_FILE_ACT, TX_FILE_LAST), KUI_ACT_PRESS,
                  KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.act_item == 8 && fake.act_action == TX_FILE_LAST);
    /* big.iso is already last: no Last button, but Skip */
    CHECK(kui_act(ui, row_button(9, MSG_FILE_ACT, TX_FILE_LAST), KUI_ACT_PRESS,
                  KUI_SOURCE_PERSON, 0) < 0);
    CHECK(kui_act(ui, row_button(9, MSG_FILE_ACT, TX_FILE_SKIP), KUI_ACT_PRESS,
                  KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.act_item == 9 && fake.act_action == TX_FILE_SKIP);
    /* Undo a Skip (row 3: notes.txt, item 4) */
    CHECK(kui_act(ui, row_button(4, MSG_FILE_ACT, TX_FILE_UNDO), KUI_ACT_PRESS,
                  KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.act_item == 4 && fake.act_action == TX_FILE_UNDO);
    /* Retry the stopped file (row 5: item 6) */
    CHECK(kui_act(ui, row_button(6, MSG_DECIDE, TJ_DECIDE_RETRY), KUI_ACT_PRESS,
                  KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.act_item == 6 && fake.act_decision == TJ_DECIDE_RETRY);
    /* A folder has no buttons */
    CHECK(kui_act(ui, row_button(1, MSG_FILE_ACT, TX_FILE_SKIP), KUI_ACT_PRESS,
                  KUI_SOURCE_PERSON, 0) < 0);
    /* An agent may look, not press: kui refuses before anything is sent. */
    int acts = fake.acts;
    CHECK(kui_act(ui, row_button(8, MSG_FILE_ACT, TX_FILE_SKIP), KUI_ACT_PRESS,
                  KUI_SOURCE_AGENT, 1) < 0);
    static const char *const pause[] = { "root", "main", "head", "pause" };
    CHECK(kui_act(ui, id_of(pause, 4), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 1) < 0);
    step(a);
    CHECK(fake.acts == acts);
    /* "Keep both for all" in the conflict group (the second) */
    static const char *const group[] = { "root", "main", "group", "in", "all" };
    kui_id gid = kui_child_id(0, kui_key("kui-root"));
    gid = kui_child_id(kui_child_id(gid, kui_key("root")), kui_key("main"));
    gid = kui_child_id(gid, kui_key_n("group", 1));
    gid = kui_child_id(kui_child_id(gid, kui_key("in")), kui_key_n("all", TJ_DECIDE_KEEP_BOTH));
    (void)group;
    CHECK(kui_act(ui, gid, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.act_reason == TJ_REASON_CONFLICT && fake.act_decision == TJ_DECIDE_KEEP_BOTH);

    /* Audit 17 M2: a press names its file (its item), not its row, and
     * its reason, not its group's place: a refresh handled between the
     * press and its message moves the rows, never the press. */
    {
        static struct tx_file_record saved[FAKE_FILES];
        uint32_t saved_count = fake.files_count;
        memcpy(saved, fake.files, sizeof saved);
        /* Skip garden.jpg (item 8, row 7); beach.jpg goes from the list
         * before the press is handled: garden.jpg is row 6 then, and
         * big.iso row 7. */
        CHECK(kui_act(ui, row_button(8, MSG_FILE_ACT, TX_FILE_SKIP), KUI_ACT_PRESS,
                      KUI_SOURCE_PERSON, 0) == 0);
        memmove(&fake.files[1], &fake.files[2], (fake.files_count - 2) * sizeof fake.files[0]);
        fake.files_count--;
        tw_tick(&t, true);
        step(a);
        CHECK(fake.act_item == 8 && fake.act_action == TX_FILE_SKIP);
        /* Stop holiday.mov; it finishes before the press is handled:
         * nothing is sent, and the notice says what it is now. */
        step(a);
        int before = fake.acts;
        CHECK(kui_act(ui, row_button(5, MSG_FILE_ACT, TX_FILE_STOP), KUI_ACT_PRESS,
                      KUI_SOURCE_PERSON, 0) == 0);
        for (uint32_t i = 0; i < fake.files_count; i++)
            if (fake.files[i].item == 5) {
                fake.files[i].state = TJ_DONE;
                fake.files[i].current = 0;
                fake.files[i].done = TJ_DONE_CREATED;
            }
        tw_tick(&t, true);
        step(a);
        CHECK(fake.acts == before);
        CHECK(t.notice_error && strstr(t.notice, "Stop: holiday.mov is") != NULL);
        /* "Keep both for all" of the conflicts (the second group); the
         * stopped file is decided first, so the conflicts are the first
         * group when the press is handled. */
        memcpy(fake.files, saved, sizeof saved);
        fake.files_count = saved_count;
        tw_tick(&t, true);
        step(a);
        CHECK(t.group_count == 2);
        fake.act_reason = 0;
        CHECK(kui_act(ui, gid, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
        fake.files[5].state = TJ_WAITING;           /* party.mov, retried */
        tw_tick(&t, true);
        CHECK(t.group_count == 1 && t.groups[0].reason == TJ_REASON_CONFLICT);
        step(a);
        CHECK(fake.act_reason == TJ_REASON_CONFLICT && fake.act_decision == TJ_DECIDE_KEEP_BOTH);
        CHECK(tw_decide_all(&t, TJ_REASON_STOPPED, TJ_DECIDE_RETRY) == -ESTALE);
        CHECK(tw_row_of_item(&t, 7) != NULL && tw_row_of_item(&t, 999) == NULL);
        CHECK(tw_decide(&t, 999, TJ_DECIDE_RETRY) == -ESTALE);
        memcpy(fake.files, saved, sizeof saved);
        fake.files_count = saved_count;
        tw_tick(&t, true);
        step(a);
        /* Audit 17 review L-1 (K1694): item numbers are per job. A file
         * button or decision drawn while another job was shown never
         * reaches this job's file of the same number. */
        {
            uint64_t shown = t.viewed_job;
            int acts = fake.acts;
            t.viewed_job = 12;              /* the last frame showed job 12 */
            CHECK(tw_decide(&t, 6, TJ_DECIDE_RETRY) == -ESTALE);
            CHECK(tw_decide_all(&t, TJ_REASON_CONFLICT, TJ_DECIDE_KEEP_BOTH) == -ESTALE);
            CHECK(tw_file_act(&t, 8, TX_FILE_SKIP) == -ESTALE);
            CHECK(fake.acts == acts && strstr(t.notice, "another job") != NULL);
            t.viewed_job = shown;
            CHECK(tw_decide(&t, 6, TJ_DECIDE_RETRY) == 0 && fake.acts == acts + 1);
        }
    }
    /* Audit 17 L2: Pause and Resume are the button's word, for the job the
     * window showed; Cancel's "Keep what is done" for the job asked about. */
    {
        static const char *const pause_id[] = { "root", "main", "head", "pause" };
        int before = fake.acts;
        CHECK(kui_act(ui, id_of(pause_id, 4), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
        fake.jobs[0].state = TX_PAUSED;             /* paused meanwhile (a full disk) */
        tw_tick(&t, true);
        step(a);
        CHECK(fake.acts == before && strstr(t.notice, "paused already") != NULL);
        fake.jobs[0].state = TX_RUNNING;
        tw_tick(&t, true);
        step(a);
        CHECK(kui_act(ui, id_of(pause_id, 4), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
        tw_choose_job(&t, 12);                      /* another job chosen meanwhile */
        step(a);
        CHECK(fake.acts == before && strstr(t.notice, "another job") != NULL);
        tw_choose_job(&t, 11);
        tw_tick(&t, true);
        step(a);
        tw_ask(&t, TW_ASK_CANCEL);                  /* asked about job 11 */
        tw_choose_job(&t, 13);
        CHECK(tw_cancel(&t) == -ESTALE && fake.acts == before);
        tw_choose_job(&t, 11);
        tw_tick(&t, true);
        step(a);
        /* a forged message that isn't the person's is refused in update */
        struct kui_msg forged = { .size = sizeof forged, .msg = MSG_FILE_ACT,
                                  .value = 8 << 4 | TX_FILE_SKIP,
                                  .source = KUI_SOURCE_AGENT, .agent = 1 };
        tw_update(a, &t, &forged, &t);
        forged.msg = MSG_PAUSE;
        tw_update(a, &t, &forged, &t);
        CHECK(fake.acts == before && strstr(t.notice, "Only the person") != NULL);
        t.notice[0] = '\0';
        step(a);
    }
    /* Pause as the person; a refusal shows in the notice */
    fake.refuse = -EINVAL;
    fake.refuse_rule = TX_RULE_NOT_NOW;
    rc = kui_act(ui, id_of(pause, 4), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    if (rc != 0)
        printf("pause as the person: %d (%s), chosen %llu, section %d\n", rc,
               kui_refusal(ui), (unsigned long long)t.chosen, (int)t.section);
    CHECK(rc == 0);
    step(a);
    CHECK(fake.control_type == TX_PAUSE && t.notice_error &&
          strstr(t.notice, "rule: not now") != NULL);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(strstr(meaning, "already copied") != NULL);
    /* The "Set aside" segment */
    static const char *const filter[] = { "root", "main", "files-head", "filter" };
    kui_id fid = kui_child_id(id_of(filter, 4), kui_key_n("f", TX_FILTER_ASIDE));
    CHECK(kui_act(ui, fid, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(t.filter == TX_FILTER_ASIDE && fake.last_filter == TX_FILTER_ASIDE &&
          t.rows_count == 2);
    /* The Queued section, then back */
    static const char *const queued[] = { "root", "side", "section" };
    kui_id qid = kui_child_id(id_of(queued, 2), kui_key_n("section", TW_QUEUED));
    rc = kui_act(ui, qid, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 1);       /* looking is fine */
    if (rc != 0)
        printf("section as an agent: %d\n", rc);
    CHECK(rc == 0);
    step(a);
    CHECK(t.section == TW_QUEUED && t.chosen == 13);
    kui_app_destroy(a);
    tw_free(&t);
}

/* --------------------------------------------------------- the pictures -- */

#define GOLDEN_RUNNING          0x581fedb0eafe8b99ull
#define GOLDEN_RUNNING_LIGHT    0xa623b1303ffcd54dull
#define GOLDEN_RUNNING_150      0x94c6c7b1a061672cull
#define GOLDEN_RUNNING_CONTRAST 0xa16912ca20972a49ull
#define GOLDEN_ASIDE            0x7a7e8f09124aa440ull
#define GOLDEN_OFFLINE          0xecd6fa59780539fbull

static void picture(const char *name, struct transfers *t, const struct kui_choices *c,
                    uint64_t expected)
{
    checks++;
    uint32_t scale = c != NULL ? c->scale : 100;
    struct gfx_surface s;
    if (gfx_surface_alloc(&s, (int32_t)(960 * scale / 100), (int32_t)(600 * scale / 100)) < 0) {
        printf("FAIL picture %s: no memory\n", name);
        failures++;
        return;
    }
    struct kui_app_def def = { .size = sizeof def, .state = t, .user = t, .view = tw_view,
                               .update = tw_update };
    kui_app *a = NULL;
    int err = kui_app_create(&def, &a);
    if (err == 0 && c != NULL && kui_app_follow(a, c, kui_system_theme(c->dark)) < 0)
        err = -EINVAL;
    if (err == 0)
        err = kui_app_frame(a, s.width, s.height);
    if (err == 0)
        kui_paint(kui_app_ui(a), &s, true);
    if (a != NULL)
        kui_app_destroy(a);
    if (err != 0) {
        printf("FAIL picture %s: not drawn (%s)\n", name, error_name(err));
        failures++;
    } else if (golden_check("transfers", name, &s, expected) < 0) {
        failures++;
    }
    gfx_surface_free(&s);
}

/* TR5: Undo asks first and says what happens; Cancel asks Keep or Remove;
 * an ended undo lists what it left; Save checksums writes a b2sum list. */
struct mem { char data[4096]; size_t size; int fail; };

static int mem_write(void *ctx, const void *data, size_t size)
{
    struct mem *m = ctx;
    if (m->fail < 0)
        return m->fail;
    if (m->size + size > sizeof m->data)
        return -ENOSPC;
    memcpy(m->data + m->size, data, size);
    m->size += size;
    return 0;
}

static void undo_world(void)
{
    world();
    struct tx_job_record *j = &fake.jobs[3];          /* a finished copy  */
    j->op = TJ_COPY;
    j->agent = 0;
    j->history = TX_HISTORY_UNDOABLE;
    strlcpy(j->title, "Photos", sizeof j->title);
    strlcpy(j->dest, "/disk/usb0", sizeof j->dest);
    j = &fake.jobs[4];                                 /* an ended undo    */
    j->job = 20;
    j->op = TJ_DELETE;
    j->flags = TJ_UNDO;
    j->state = TX_FINISHED;
    j->history = TX_HISTORY_UNDO;
    j->undoes = 8;
    j->items_total = 9;
    j->items_done = 9;
    j->items_left = 2;
    strlcpy(j->title, "Photos", sizeof j->title);
    j = &fake.jobs[5];                                 /* the one it undid */
    j->job = 8;
    j->op = TJ_COPY;
    j->state = TX_FINISHED;
    j->history = TX_HISTORY_UNDONE;
    j->undone_by = 20;
    j->items_total = 9;
    j->items_done = 9;
    strlcpy(j->title, "Photos", sizeof j->title);
    strlcpy(j->dest, "/disk/usb0", sizeof j->dest);
    fake.count = 6;
}

/* Choose a job as a person does: its section, then it, in the sidebar. */
static void choose(kui_ui *ui, kui_app *a, enum tw_section s, uint64_t job)
{
    static const char *const side[] = { "root", "side" };
    kui_id id = id_of(side, 2);
    CHECK(kui_act(ui, kui_child_id(id, kui_key_n("section", (uint64_t)s)), KUI_ACT_PRESS,
                  KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(kui_act(ui, kui_child_id(id, kui_key_n("job", job)), KUI_ACT_PRESS,
                  KUI_SOURCE_PERSON, 0) == 0);
    step(a);
}

static void test_undo(void)
{
    char s[512];
    undo_world();
    /* Words. */
    CHECK(tw_can_undo(&fake.jobs[3]) && tw_has_sums(&fake.jobs[3]));
    CHECK(!tw_can_undo(&fake.jobs[5]) && !tw_can_undo(&fake.jobs[4]) && !tw_has_sums(&fake.jobs[4]));
    CHECK(!tw_has_sums(&fake.jobs[0]));                 /* (running)       */
    tw_job_title(&fake.jobs[4], s, sizeof s);
    CHECK_STR(s, "Undone: 9 items");
    tw_job_line(&fake.jobs[4], s, sizeof s);
    CHECK_STR(s, "Undoes job 8 \xC2\xB7 Photos");
    tw_job_status(&fake.jobs[5], s, sizeof s);
    CHECK_STR(s, "undone");
    tw_sums_name(&fake.jobs[3], s, sizeof s);
    CHECK_STR(s, "Photos.b2sum");
    struct tx_job_record odd = { .job = 1 };
    strlcpy(odd.title, "a/b\n", sizeof odd.title);
    tw_sums_name(&odd, s, sizeof s);
    CHECK_STR(s, "a_b_.b2sum");
    strlcpy(odd.title, "..", sizeof odd.title);
    tw_sums_name(&odd, s, sizeof s);
    CHECK_STR(s, "checksums.b2sum");

    static struct transfers t;
    tw_init(&t, &fake_io);
    struct kui_app_def def = { .size = sizeof def, .state = &t, .user = &t, .view = tw_view,
                               .update = tw_update };
    kui_app *a = NULL;
    CHECK(kui_app_create(&def, &a) == 0);
    if (a == NULL)
        return;
    tw_tick(&t, true);
    kui_ui *ui = kui_app_ui(a);
    char meaning[16384];
    static const char *const cancel[] = { "root", "main", "head", "cancel" };
    static const char *const keep[] = { "root", "main", "ask", "ask-buttons", "ask-keep" };
    static const char *const remove[] = { "root", "main", "ask", "ask-buttons", "ask-remove" };
    static const char *const go_on[] = { "root", "main", "ask", "ask-buttons", "ask-close" };
    static const char *const undo[] = { "root", "main", "head", "undo" };
    static const char *const do_undo[] = { "root", "main", "ask", "ask-buttons", "ask-undo" };

    /* Cancel asks; nothing is sent until a choice. */
    tw_choose_job(&t, 11);
    step(a);
    int acts = fake.acts;
    CHECK(kui_act(ui, id_of(cancel, 4), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(fake.acts == acts && strstr(meaning, "Cancel this copy?") != NULL);
    CHECK(kui_act(ui, id_of(remove, 5), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 1) < 0);
    CHECK(kui_act(ui, id_of(go_on, 5), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.acts == acts && t.ask == TW_ASK_NONE);
    CHECK(kui_act(ui, id_of(cancel, 4), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(kui_act(ui, id_of(remove, 5), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.control_type == TX_CANCEL_REMOVE && fake.act_job == 11 && t.ask == TW_ASK_NONE);
    CHECK(kui_act(ui, id_of(cancel, 4), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(kui_act(ui, id_of(keep, 5), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.control_type == TX_CANCEL && fake.act_job == 11);

    /* Undo says what happens first; Keep sends nothing; Undo copy undoes. */
    choose(ui, a, TW_HISTORY, 9);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(strstr(meaning, "Save checksums") != NULL);
    acts = fake.acts;
    CHECK(kui_act(ui, id_of(undo, 4), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 1) < 0);
    CHECK(kui_act(ui, id_of(undo, 4), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(fake.acts == acts && strstr(meaning, "Undo this copy? The 7 items it made are "
                                               "deleted") != NULL);
    CHECK(kui_act(ui, id_of(go_on, 5), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.acts == acts);
    CHECK(kui_act(ui, id_of(undo, 4), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(kui_act(ui, id_of(do_undo, 5), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 1) < 0);
    CHECK(kui_act(ui, id_of(do_undo, 5), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.control_type == TX_UNDO && fake.act_job == 9);
    /* The answer goes to the job asked about, or nowhere (the fresh
     * review): asked about 9, then 8 chosen behind the question. */
    acts = fake.acts;
    tw_choose_job(&t, 9);
    tw_ask(&t, TW_ASK_UNDO);
    tw_choose_job(&t, 8);
    CHECK(tw_undo(&t) == -ESTALE && fake.acts == acts);
    CHECK(tw_undo(&t) == -ESTALE && fake.acts == acts);   /* (closed) */
    tw_ask(&t, TW_ASK_UNDO);
    CHECK(tw_cancel_remove(&t) == -ESTALE && fake.acts == acts);
    /* The question closes if another job is chosen (it was about that one). */
    CHECK(kui_act(ui, id_of(undo, 4), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    choose(ui, a, TW_HISTORY, 8);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(strstr(meaning, "Undo this") == NULL);       /* (8 is undone)   */

    /* An ended undo: what it left, read once. */
    choose(ui, a, TW_HISTORY, 20);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(fake.left_calls == 1 && t.left_count == 2);
    CHECK(strstr(meaning, "Left as they were: 2") != NULL &&
          strstr(meaning, "/disk/usb0/Photos/beach.jpg") != NULL &&
          strstr(meaning, "changed since the job") != NULL &&
          strstr(meaning, "holds things the job didn't make") != NULL);

    /* Checksums: b2sum lines across pages; a failed write; none at all. */
    struct mem m = { .size = 0 };
    fake.sums_count = 3;
    CHECK(tw_write_sums(&t, 9, mem_write, &m) == 3 && fake.sums_calls == 2);
    static char want[3 * TL_LINE_MAX];
    size_t wanted = 0;
    for (uint32_t i = 0; i < 3; i++) {
        uint8_t sum[TJ_SUM_SIZE];
        char path[32], line[TL_LINE_MAX];
        memset(sum, (int)(0x10 + i), sizeof sum);
        snprintf(path, sizeof path, "Photos/%u.jpg", i);
        CHECK(tl_line(sum, path, line, sizeof line) > 0);
        size_t n = strlen(line);
        memcpy(want + wanted, line, n);
        wanted += n;
    }
    CHECK(m.size == wanted && memcmp(m.data, want, m.size) == 0);
    struct mem bad = { .fail = -EIO };
    CHECK(tw_write_sums(&t, 9, mem_write, &bad) == -EIO);
    fake.sums_count = 0;
    struct mem none = { .size = 0 };
    CHECK(tw_write_sums(&t, 9, mem_write, &none) == -ENOENT && none.size == 0 &&
          strstr(t.notice, "no checksums") != NULL);
    kui_app_destroy(a);
    tw_free(&t);
}

/* Check a folder (TR5 step 4): the person's button in History; the list's
 * folder is checked; an ended check lists what is not as the list says. */
static void test_check(void)
{
    char s[512];
    undo_world();
    struct tx_job_record *j = &fake.jobs[4];             /* an ended check */
    j->op = TJ_CHECK;
    j->flags = 0;
    j->history = 0;
    j->undoes = 0;
    j->items_left = 2;
    strlcpy(j->dest, "/disk/usb0/Photos.b2sum", sizeof j->dest);
    fake.left_check = true;
    tw_job_title(j, s, sizeof s);
    CHECK_STR(s, "Checked 9 items");
    tw_job_line(j, s, sizeof s);
    CHECK_STR(s, "Photos against the list /disk/usb0/Photos.b2sum");
    CHECK(!tw_can_undo(j) && !tw_has_sums(j));

    static struct transfers t;
    tw_init(&t, &fake_io);
    struct kui_app_def def = { .size = sizeof def, .state = &t, .user = &t, .view = tw_view,
                               .update = tw_update };
    kui_app *a = NULL;
    CHECK(kui_app_create(&def, &a) == 0);
    if (a == NULL)
        return;
    tw_tick(&t, true);
    kui_ui *ui = kui_app_ui(a);
    char meaning[16384];
    step(a);                                           /* (the first view) */
    choose(ui, a, TW_HISTORY, 20);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(fake.left_calls == 1 && t.left_count == 2);
    CHECK(strstr(meaning, "Not as the list says: 2") != NULL &&
          strstr(meaning, "its checksum differs") != NULL &&
          strstr(meaning, "Check a folder\xE2\x80\xA6") != NULL);
    /* The button is the person's; without a desktop, it says so. */
    static const char *const check[] = { "root", "side", "check" };
    CHECK(kui_act(ui, id_of(check, 3), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 1) < 0);
    CHECK(kui_act(ui, id_of(check, 3), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.check_calls == 0 && t.notice_error && t.check_request == 0);
    /* The chosen list: its folder checked against it. */
    CHECK(tw_check(&t, "/disk/usb0/Photos/Photos.b2sum") == 0 && fake.check_calls == 1);
    CHECK_STR(fake.check_list, "/disk/usb0/Photos/Photos.b2sum");
    CHECK_STR(fake.check_folder, "/disk/usb0/Photos");
    CHECK(!t.notice_error && strstr(t.notice, "job 31") != NULL);
    CHECK(tw_check(&t, "/top.b2sum") == -EINVAL && fake.check_calls == 1 && t.notice_error);
    CHECK(tw_check(&t, "/disk/") == -EINVAL && fake.check_calls == 1);
    fake.check_err = -EINVAL;
    CHECK(tw_check(&t, "/disk/x.b2sum") == -EINVAL && fake.check_calls == 2 &&
          strstr(t.notice, "clean, whole path") != NULL);
    /* Not in Running's side bar (its approved look). */
    choose(ui, a, TW_RUNNING, 11);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(strstr(meaning, "Check a folder\xE2\x80\xA6") == NULL);
    kui_app_destroy(a);
    tw_free(&t);
}

/* An agent's job waits for the person's yes (TR6). */
static void test_asking(void)
{
    char s[512];
    world();
    struct tx_job_record *j = &fake.jobs[2];
    j->state = TX_ASKING;
    j->agent = 3;
    j->items_aside = 0;
    tw_job_title(j, s, sizeof s);
    CHECK(strncmp(s, "An agent asks to ", 17) == 0);
    tw_job_status(j, s, sizeof s);
    CHECK_STR(s, "waits for your yes");
    CHECK(tw_section_of(j) == TW_WAITING);

    static struct transfers t;
    tw_init(&t, &fake_io);
    struct kui_app_def def = { .size = sizeof def, .state = &t, .user = &t, .view = tw_view,
                               .update = tw_update };
    kui_app *a = NULL;
    CHECK(kui_app_create(&def, &a) == 0);
    if (a == NULL)
        return;
    tw_tick(&t, true);
    kui_ui *ui = kui_app_ui(a);
    char meaning[16384];
    step(a);
    choose(ui, a, TW_WAITING, j->job);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(strstr(meaning, "Allow") != NULL);
    CHECK(strstr(meaning, "Deny") != NULL);
    CHECK(strstr(meaning, "Nothing has been done yet") != NULL);   /* (first: names are cut at 200) */
    /* Only the person's press counts; an agent's is refused by kui. */
    static const char *const allow[] = { "root", "main", "head", "allow" };
    static const char *const deny[] = { "root", "main", "head", "deny" };
    fake.control_type = 0;
    CHECK(kui_act(ui, id_of(allow, 4), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 1) < 0);
    step(a);
    CHECK(fake.control_type == 0);
    CHECK(kui_act(ui, id_of(allow, 4), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.control_type == TX_ALLOW && fake.act_job == j->job &&
          strstr(t.notice, "Allowed") != NULL);
    CHECK(kui_act(ui, id_of(deny, 4), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a);
    CHECK(fake.control_type == TX_DENY && strstr(t.notice, "Denied") != NULL);
    /* A refusal says the rule (a grant taken back meanwhile). */
    fake.refuse = -EACCES;
    fake.refuse_rule = TX_RULE_GRANTS;
    CHECK(tw_answer(&t, true) == -EACCES && t.notice_error &&
          strstr(t.notice, "outside the agent's grants") != NULL);
    /* Not for a job that doesn't wait for a yes. */
    j->state = TX_WAITING;
    j->items_aside = 2;
    tw_tick(&t, true);
    fake.control_type = 0;
    CHECK(tw_answer(&t, true) == -EINVAL && fake.control_type == 0);
    kui_app_destroy(a);
    tw_free(&t);
}

static void test_pictures(void)
{
    static struct transfers t;
    world();
    tw_init(&t, &fake_io);
    tw_tick(&t, true);
    picture("running", &t, NULL, GOLDEN_RUNNING);
    struct kui_choices light = *kui_get_choices(NULL);
    light.dark = false;
    picture("running-light", &t, &light, GOLDEN_RUNNING_LIGHT);
    struct kui_choices big = *kui_get_choices(NULL);
    big.scale = 150;
    picture("running-150", &t, &big, GOLDEN_RUNNING_150);
    struct kui_choices contrast = *kui_get_choices(NULL);
    contrast.high_contrast = true;
    picture("running-contrast", &t, &contrast, GOLDEN_RUNNING_CONTRAST);
    /* The set-aside filter, with its groups */
    tw_set_filter(&t, TX_FILTER_ASIDE);
    tw_tick(&t, true);
    picture("aside", &t, NULL, GOLDEN_ASIDE);
    tw_free(&t);
    /* No service */
    fake.connect_err = -ENOENT;
    tw_init(&t, &fake_io);
    tw_tick(&t, true);
    picture("offline", &t, NULL, GOLDEN_OFFLINE);
    tw_free(&t);
}

int tw_selftest(void)
{
    test_words();
    test_model();
    test_window();
    test_undo();
    test_check();
    test_asking();
    test_pictures();
    printf("transfers selftest: %d checks, %d failed\n", checks, failures);
    return failures > 255 ? 255 : failures;
}

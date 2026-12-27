/*
 * main.c - the Transfers window (TR3; docs/TRANSFERS.md section 13): every
 * copy, move and delete of the person's account, live, with Pause, Cancel
 * and, for each file, Stop, Skip, Last and Undo. The panel's Transfers
 * item opens it. transfers.h has the picture; model.c the state; view.c
 * the controls.
 *
 * The real io below is transferk through the client library (user/
 * transfer/client.c): the desktop hands out transferk's port
 * (WM_TRANSFER_CONNECT), the window says hello and watches its jobs
 * (TX_WATCH), and kui wakes it when progress comes (kui_watch on its
 * port). Nothing is decided here that transferk does not decide again:
 * a refused button shows the service's words and rule.
 */
#include "transfers.h"
#include "transfer/client.h"
#include "golden.h"

static struct tc_client client = { .service = -1, .port = -1 };
static int progress_seen;

static void on_progress(void *arg, const struct tx_progress *p)
{
    (void)arg;
    (void)p;
    progress_seen++;                    /* (the window reads TX_LIST itself) */
}

static int real_connect(void *user, int *watch_handle)
{
    (void)user;
    int err = tc_connect(&client);
    if (err < 0)
        return err;
    client.on_progress = on_progress;
    struct tx_reply r;
    err = tc_watch(&client, true, &r);
    if (err < 0) {
        tc_close(&client);
        return err;
    }
    *watch_handle = client.port;
    return 0;
}

static void real_disconnect(void *user)
{
    (void)user;
    tc_close(&client);
}

static int real_poll(void *user)
{
    (void)user;
    progress_seen = 0;
    int err = tc_poll(&client);
    return err < 0 ? err : progress_seen;
}

static int real_list(void *user, struct tx_job_record **jobs, uint32_t *count,
                     struct tx_reply *reply)
{
    (void)user;
    return tc_list(&client, jobs, count, reply);
}

static int real_files(void *user, uint64_t job, uint32_t from, uint8_t filter,
                      struct tx_files_head *head, struct tx_file_record **files, uint32_t *next,
                      struct tx_reply *reply)
{
    (void)user;
    return tc_files(&client, job, from, filter, head, files, next, reply);
}

static int real_items(void *user, uint64_t job, uint32_t from, struct tx_item_record **items,
                      uint32_t *count, uint32_t *next, struct tx_reply *reply)
{
    (void)user;
    return tc_items(&client, job, from, items, count, next, reply);
}

static int real_control(void *user, uint16_t type, uint64_t job, struct tx_reply *reply)
{
    (void)user;
    return tc_control(&client, type, job, reply);
}

static int real_decide(void *user, uint64_t job, uint32_t item, uint8_t decision,
                       struct tx_reply *reply)
{
    (void)user;
    return tc_decide(&client, job, item, decision, reply);
}

static int real_decide_all(void *user, uint64_t job, uint8_t reason, uint8_t decision,
                           struct tx_reply *reply)
{
    (void)user;
    return tc_decide_all(&client, job, reason, decision, reply);
}

static int real_file_act(void *user, uint64_t job, uint32_t item, uint8_t action,
                         struct tx_reply *reply)
{
    (void)user;
    return tc_file_act(&client, job, item, action, reply);
}

static int real_sums(void *user, uint64_t job, uint32_t from, struct tx_sum_record **sums,
                     uint32_t *count, uint32_t *next, struct tx_reply *reply)
{
    (void)user;
    return tc_sums(&client, job, from, sums, count, next, reply);
}

static int real_left(void *user, uint64_t job, uint32_t from, struct tx_item_record **items,
                     uint32_t *count, uint32_t *next, struct tx_reply *reply)
{
    (void)user;
    return tc_left(&client, job, from, items, count, next, reply);
}

static int real_check(void *user, const char *list, const char *folder, uint64_t *job,
                      struct tx_reply *reply)
{
    (void)user;
    const char *src[] = { folder };
    return tc_job_new(&client, TJ_CHECK, TJ_ASK, 0, list, src, 1, job, reply);
}

static uint64_t real_now_ms(void *user)
{
    (void)user;
    return uptime_ms();
}

const struct tw_io tw_real_io = {
    .connect = real_connect, .disconnect = real_disconnect, .poll = real_poll,
    .list = real_list, .files = real_files, .items = real_items, .control = real_control,
    .decide = real_decide, .decide_all = real_decide_all, .file_act = real_file_act,
    .sums = real_sums, .left = real_left, .check = real_check, .now_ms = real_now_ms,
};

static int setup(kui_app *app, void *user)
{
    struct transfers *t = user;
    t->app = app;
    int timer = kui_timer_start(app, MSG_TICK, TW_TICK_MS, true);
    if (timer < 0)
        return timer;
    t->timer = timer;
    tw_tick(t, true);
    if (t->watch_handle >= 0)
        kui_watch(app, t->watch_handle, MSG_SERVICE);
    return 0;
}

static void usage(void)
{
    printf("usage: transfers [--selftest [--golden-out FOLDER]]\n");
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        for (int i = 2; i < argc; i++)
            if (!golden_option(argc, argv, &i)) {
                usage();
                return 2;
            }
        return tw_selftest();
    }
    if (argc > 1) {
        usage();
        return 2;
    }
    static struct transfers t;
    tw_init(&t, &tw_real_io);
    struct kui_app_def def = {
        .size = sizeof def, .title = "Transfers", .icon = "transfers", .width = 960,
        .height = 600, .resizable = true, .state = &t, .view = tw_view, .update = tw_update,
        .user = &t, .keys_msg = MSG_KEYS, .setup = setup, .close_msg = MSG_CLOSE,
    };
    int code = kui_run_app(&def);
    tw_free(&t);
    if (code < 0) {
        printf("transfers: can't open a window: %s\n", error_name(code));
        return 1;
    }
    return code;
}

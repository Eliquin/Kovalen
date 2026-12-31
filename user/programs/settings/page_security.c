/*
 * page_security.c - Privacy & Security: where programs may start from,
 * the protected security service, your own randomness and (for root) the
 * security log; the way to its sub-pages, Firewall and AI and agents.
 *
 * WHERE IT COMES FROM (SYS_SECURITY, abi/security.h; user/include/security.h)
 *   SECURITY_STATUS     the service (running, restarts, given up), whether
 *                       execution control is on (execpolicy=off turns it
 *                       off), where the account store is kept, how many
 *                       programs were refused, whether root still has the
 *                       built-in password
 *   SECURITY_PLACES     the places root allowed besides /bin, each with the
 *                       disk (and the volume's serial number) it is on
 *   SECURITY_DISALLOW   root's "Remove" on a place
 *   SECURITY_EVENTS     root: the newest lines of the security log
 * Allowing a NEW place stays with the `security` tool in the Terminal
 * ("security allow /disk/apps"): it is rare, and a path typed by hand is
 * what the command line is for. The page says so.
 *
 * Everyone may look at the status and the places; the kernel answers
 * -EPERM to anyone but root for DISALLOW and EVENTS, and the page greys
 * those out for others.
 *
 * YOUR OWN RANDOMNESS (owner, 16 December 2026: no other system lets a
 * person see and add to their keys' randomness; it must be honest)
 *   HWINFO_RANDOM        what the kernel's random generator is built on:
 *                        ready or not and from what, the saved seed, what
 *                        the keyboard and the mouse earned and their health
 *   SECURITY_RANDOM_FOLD the person's input folded into a new key now
 * "Add my randomness" opens a training area: the person moves the mouse
 * in it and types anything. The kernel sees every event on its own input
 * path, judges it, and credits the irregular ones within each source's
 * cap; the page only shows what the input EARNED since the start (read
 * ~10 times a second) and never what was typed - the keys go nowhere but
 * a count. At 256 bits, or at Done, it asks for the fold and says "A new
 * key was made from your input". Cancel folds nothing; nothing is lost
 * either: every event was mixed into the pool anyway, and goes into the
 * key at the generator's next reseed.
 */
#include "settingsapp.h"
#include "security.h"

enum { ID_REMOVE = 1, ID_RANDOM_START, ID_RANDOM_DONE, ID_RANDOM_CANCEL, ID_RANDOM_AREA,
       ID_OPEN };

#define TRAIN_LOOK_MS    100        /* the kernel's counts, while training */
#define FOLD_RETRY_MS    400        /* "once a second": ask again           */

#define EVENTS_SHOWN 8

static struct security_status status;
static bool have_status;
static struct security_place places[SECURITY_PLACES_MAX];
static int place_count;
static struct security_event events[EVENTS_SHOWN];
static int event_count;
static bool root;
static char error[120];

/* Your own randomness. */
static struct hwinfo_random random_now, random_start;
static struct randomness_view view;
static uint64_t next_look;              /* while training or folding       */

/* The kernel's answer into random_now; false if it gave none. */
static bool read_random(void)
{
    memset(&random_now, 0, sizeof random_now);
    long n = hwinfo(HWINFO_RANDOM, &random_now, sizeof random_now, 0);
    return n >= (long)offsetof(struct hwinfo_random, sources);
}

/* The view's numbers from random_now (and the start's, while training). */
static void update_view(void)
{
    const struct hwinfo_random *r = &random_now;
    view.ready = (r->flags & HWINFO_RANDOM_READY) != 0;
    view.cpu_counted = (r->flags & HWINFO_RANDOM_CPU_COUNTED) != 0;
    view.cpu_untrusted = (r->flags & HWINFO_RANDOM_CPU_UNTRUSTED) != 0;
    view.cpu_source = r->cpu_source;
    view.seed_state = r->seed_state;
    view.seed_trusted = (r->flags & HWINFO_RANDOM_SEED_TRUSTED) != 0;
    view.jitter_bits = r->jitter_bits;
    uint64_t eighths = 0;
    for (uint32_t i = 0; i < r->source_count && i < HWINFO_RANDOM_SOURCES_MAX; i++)
        eighths += r->sources[i].earned_eighths;
    view.input_bits = eighths / 8 > UINT32_MAX ? UINT32_MAX : (uint32_t)(eighths / 8);
    view.goal_bits = RANDOMNESS_GOAL_BITS;
    uint32_t caps = 0;
    for (int i = 0; i < 2; i++) {
        bool there = (uint32_t)i < r->source_count;
        view.source[i].cap = there ? r->sources[i].cap_bits_per_s : 0;
        view.source[i].healthy = !there || r->sources[i].health == HWINFO_RANDOM_HEALTH_GOOD;
        view.source[i].earned_bits = randomness_earned_bits(&random_start, r, i);
        if (view.source[i].healthy)
            caps += view.source[i].cap;
    }
    view.earned_bits = randomness_earned_bits(&random_start, r, -1);
    view.seconds_left = randomness_seconds_left(view.earned_bits, view.goal_bits, caps);
}

static void look_again(void)
{
    view.known = read_random();
    update_view();
}

static void read_all(void)
{
    struct account_entry me;
    root = identity(&me) == 0 && me.uid == 0;
    have_status = security_status(&status) == 0;
    if (!have_status)
        memset(&status, 0, sizeof status);
    status.store[sizeof status.store - 1] = '\0';
    long n = security_places(places, SECURITY_PLACES_MAX);
    place_count = n < 0 ? 0 : n > SECURITY_PLACES_MAX ? SECURITY_PLACES_MAX : (int)n;
    for (int i = 0; i < place_count; i++) {
        places[i].path[sizeof places[i].path - 1] = '\0';
        places[i].device[sizeof places[i].device - 1] = '\0';
    }
    event_count = 0;
    if (root && status.last_event > 0) {
        /* The newest EVENTS_SHOWN: ask from just before them. */
        uint64_t after = status.last_event > EVENTS_SHOWN ? status.last_event - EVENTS_SHOWN : 0;
        long e = security_events(events, EVENTS_SHOWN, after);
        event_count = e < 0 ? 0 : e > EVENTS_SHOWN ? EVENTS_SHOWN : (int)e;
        for (int i = 0; i < event_count; i++) {
            events[i].subject[sizeof events[i].subject - 1] = '\0';
            events[i].detail[sizeof events[i].detail - 1] = '\0';
        }
    }
}

static void enter(void)
{
    error[0] = '\0';
    read_all();
    look_again();
}

static bool tick(void)
{
    struct security_status before = status;
    int before_places = place_count;
    read_all();
    struct randomness_view old = view;
    if (view.stage != RANDOMNESS_TRAINING && view.stage != RANDOMNESS_FOLDING)
        look_again();                   /* (training reads it more often) */
    return before.flags != status.flags || before.places != status.places ||
           before.last_event != status.last_event || before.service_pid != status.service_pid ||
           before_places != place_count || old.ready != view.ready ||
           old.seed_state != view.seed_state || old.input_bits != view.input_bits;
}

/* ------------------------------------------------- your own randomness -- */

static void start_training(void)
{
    if (!read_random()) {
        view.known = false;
        view.stage = RANDOMNESS_FAILED;
        view.error = -ENOSYS;
        return;
    }
    random_start = random_now;
    view.known = true;
    view.stage = RANDOMNESS_TRAINING;
    view.trail_count = 0;
    view.error = 0;
    update_view();
    next_look = uptime_ms() + TRAIN_LOOK_MS;
    app_work_soon();
}

/* Ask the kernel to fold it in: done, or (once a second) again soon. */
static void fold(void)
{
    int err = security_random_fold();
    if (err == 0) {
        view.stage = RANDOMNESS_DONE;
        look_again();
        return;
    }
    if (err == -EAGAIN) {
        view.stage = RANDOMNESS_FOLDING;
        next_look = uptime_ms() + FOLD_RETRY_MS;
        app_work_soon();
        return;
    }
    view.stage = RANDOMNESS_FAILED;
    view.error = err;
}

/* Background work while training: the kernel's counts, ~10 times a
 * second; the goal reached: the fold. */
static uint64_t work(uint64_t now)
{
    if (view.stage != RANDOMNESS_TRAINING && view.stage != RANDOMNESS_FOLDING)
        return UINT64_MAX;
    if (now < next_look)
        return next_look;
    if (view.stage == RANDOMNESS_FOLDING) {
        fold();
        return view.stage == RANDOMNESS_FOLDING ? next_look : UINT64_MAX;
    }
    view.known = read_random();
    update_view();
    if (view.earned_bits >= view.goal_bits)
        fold();
    next_look = now + TRAIN_LOOK_MS;
    return view.stage == RANDOMNESS_TRAINING || view.stage == RANDOMNESS_FOLDING ? next_look
                                                                                  : UINT64_MAX;
}

/* The pointer in the training area leaves a trail (it is the kernel that
 * counts the movement; the trail only shows the person they are in the
 * right place). x, y: in the area, pixels. */
static uint32_t trail_version;

static void trail_add(int32_t x, int32_t y)
{
    if (view.stage != RANDOMNESS_TRAINING || x < 0 || y < 0 || x > INT16_MAX || y > INT16_MAX)
        return;
    if (view.trail_count == RANDOMNESS_TRAIL_MAX) {
        memmove(view.trail[0], view.trail[1], sizeof view.trail[0] * (RANDOMNESS_TRAIL_MAX - 1));
        view.trail_count--;
    }
    view.trail[view.trail_count][0] = (int16_t)x;
    view.trail[view.trail_count][1] = (int16_t)y;
    view.trail_count++;
    trail_version++;
}

/* The training area: a field, the trail in it (older parts fainter), or
 * the invitation while there is none. user: the view. */
static void paint_area(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    const struct randomness_view *v = user;
    int32_t radius = (int32_t)(8 * scale / 100);
    gfx_fill_round_rect(s, r, radius, kui_theme_color(theme, KUI_C_FIELD));
    gfx_draw_round_rect(s, r, radius, 1, kui_theme_color(theme, KUI_C_FIELD_BORDER));
    uint32_t accent = kui_theme_color(theme, KUI_C_ACCENT);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, r);
    float width = 2.0f * (float)scale / 100.0f;
    for (int i = 1; i < v->trail_count; i++) {
        uint32_t alpha = (uint32_t)(0x30 + 0xC0 * i / v->trail_count);
        gfx_draw_line_smooth(s, (float)(r.x + v->trail[i - 1][0]),
                             (float)(r.y + v->trail[i - 1][1]), (float)(r.x + v->trail[i][0]),
                             (float)(r.y + v->trail[i][1]), width,
                             (accent & 0x00FFFFFFu) | (alpha << 24));
    }
    if (v->trail_count > 0) {
        const int16_t *last = v->trail[v->trail_count - 1];
        gfx_fill_circle(s, (float)(r.x + last[0]), (float)(r.y + last[1]),
                        4.0f * (float)scale / 100.0f, accent);
    }
    s->clip = saved;
}

static struct kui_painter area_painter = { .paint = paint_area };

void randomness_view_section(kui_ui *ui, const struct randomness_view *v, int area_id)
{
    part_heading(ui, "Your own randomness");
    if (!v->known) {
        part_note(ui, "This kernel doesn't say what its random generator is built on.");
        return;
    }
    /* What it stands on now. */
    struct hwinfo_random as_now;
    memset(&as_now, 0, sizeof as_now);
    as_now.flags = (v->ready ? HWINFO_RANDOM_READY : 0) |
                   (v->cpu_counted ? HWINFO_RANDOM_CPU_COUNTED : 0) |
                   (v->seed_trusted ? HWINFO_RANDOM_SEED_TRUSTED : 0);
    as_now.cpu_source = v->cpu_source;
    as_now.input_bits = v->input_bits;
    as_now.jitter_bits = v->jitter_bits;
    as_now.ready_bits = RANDOMNESS_GOAL_BITS;
    char status_line[96], input_line[64], line[160];
    randomness_status_text(&as_now, status_line, sizeof status_line);
    snprintf(input_line, sizeof input_line, "%u bit%s earned since startup", v->input_bits,
             v->input_bits == 1 ? "" : "s");
    part_card_open(ui, "random");
    part_row_open(ui, "Random generator", status_line);
    part_dot(ui, v->ready ? DOT_GOOD : DOT_WARNING);
    part_close(ui);
    part_line(ui);
    part_value(ui, "Saved seed", randomness_seed_text(v->seed_state), NULL);
    part_line(ui);
    part_value(ui, "Your input", input_line, NULL);
    part_close(ui);
    part_note(ui, v->cpu_counted
        ? "The processor's own generator already seeds Kovalen. Your movements and typing are "
          "mixed in on top of it, so even a flaw in the processor's generator would not be "
          "enough to predict your keys."
        : v->cpu_untrusted
        ? "Kovalen was started not to count on the processor's generator "
          "(random.trust_cpu=off), so your movements and typing are what make your keys "
          "unpredictable."
        : "This processor has no generator Kovalen counts on, so your movements and typing are "
          "what make your keys unpredictable.");

    switch (v->stage) {
    case RANDOMNESS_IDLE:
    case RANDOMNESS_CANCELLED:
    case RANDOMNESS_FAILED:
        if (v->stage == RANDOMNESS_CANCELLED)
            part_note(ui, "Stopped without making a new key. Nothing is lost: everything you "
                          "typed and moved was mixed in anyway, and goes into the next key "
                          "the generator makes.");
        if (v->stage == RANDOMNESS_FAILED) {
            snprintf(line, sizeof line, "No new key was made: %s.",
                     v->error == -EPERM ? "only the person logged in can do this"
                     : v->error == -EACCES ? "an agent may not do this"
                     : error_name(v->error));
            part_status(ui, line, DOT_DANGER);
        }
        part_card_open(ui, "random-start");
        part_action(ui, "Add my randomness", "About 20 seconds or more: the kernel counts at "
                    "most 4 bits a second from the keyboard and 8 from the mouse, and only "
                    "input that isn't regular", "Start", ID_RANDOM_START, 0, PART_PRIMARY,
                    true);
        part_close(ui);
        return;
    case RANDOMNESS_DONE:
        snprintf(line, sizeof line, "%u bits your input earned were folded in at once",
                 v->earned_bits);
        part_card_open(ui, "random-done");
        part_row_open(ui, "A new key was made from your input", line);
        part_dot(ui, DOT_GOOD);
        part_close(ui);
        part_line(ui);
        part_action(ui, "Add more", NULL, "Start", ID_RANDOM_START, 0, PART_NORMAL, true);
        part_close(ui);
        return;
    case RANDOMNESS_TRAINING:
    case RANDOMNESS_FOLDING:
        break;
    }

    /* The training area. It takes the pointer (KUI_TRACK) and, while
     * focused, every key raw (KUI_RAW_KEYS): what is typed goes nowhere
     * - the kernel has already judged the event on its own input path.
     * Esc stops; Done and Cancel are under it. */
    kui_column(ui, .key = part_anchor_key("Training area"), .width = KUI_GROW, .gap = 8,
               .background = KUI_TOKEN(KUI_C_CARD), .border = KUI_TOKEN(KUI_C_CARD_BORDER),
               .radius = 8, .pad = { .left = 14, .right = 14, .top = 14, .bottom = 12 },
               .name = "Training area") {
        area_painter.user = (void *)v;  /* the view described, not the page's own */
        area_painter.version = trail_version * 2 + (uint32_t)(v->trail_count == 0) +
                               (uint32_t)v->trail_count * 0x10000u;
        kui_stack(ui, .key = kui_key("field"), .width = KUI_GROW, .height = KUI_FIXED(120)) {
            kui_custom(ui, .key = kui_key("area"), .painter = &area_painter,
                       .width = KUI_GROW, .height = KUI_GROW, .msg = PM(area_id),
                       .flags = KUI_TRACK | KUI_FOCUSABLE | KUI_RAW_KEYS,
                       .name = "Training area: move the mouse and type here");
            if (v->trail_count == 0)
                kui_row(ui, .key = kui_key("hint"), .width = KUI_GROW, .height = KUI_GROW,
                        .align_x = KUI_CENTER, .align_y = KUI_CENTER)
                    kui_text(ui, "Move the mouse here, and type anything - the keys go nowhere",
                             .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
        if (v->stage == RANDOMNESS_FOLDING)
            snprintf(line, sizeof line, "%u of %u bits - making the new key...",
                     v->earned_bits, v->goal_bits);
        else
            snprintf(line, sizeof line, "%u of %u bits earned", v->earned_bits, v->goal_bits);
        kui_row(ui, .key = kui_key("count"), .width = KUI_GROW) {
            kui_text(ui, line, .width = KUI_GROW);
            if (v->stage == RANDOMNESS_TRAINING && v->seconds_left > 0) {
                char left[48];
                snprintf(left, sizeof left, "at least %u s more", v->seconds_left);
                kui_text(ui, left, .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
        }
        kui_progress(ui, .key = kui_key("bar"), .value = v->earned_bits, .min = 0,
                     .max = v->goal_bits, .width = KUI_GROW, .name = "Bits earned");
    }

    /* Each source: its health, what it earned, its cap. */
    static const char *const names[2] = { "Keyboard", "Mouse" };
    part_card_open(ui, "sources");
    for (int i = 0; i < 2; i++) {
        char detail[120], value[32];
        if (v->source[i].healthy)
            snprintf(detail, sizeof detail, "Healthy - earns at most %u bits a second",
                     v->source[i].cap);
        else
            snprintf(detail, sizeof detail, "Failed a health test: earns nothing until its "
                     "timing looks like a person's again");
        snprintf(value, sizeof value, "%u bit%s", v->source[i].earned_bits,
                 v->source[i].earned_bits == 1 ? "" : "s");
        if (i > 0)
            part_line(ui);
        part_value(ui, names[i], detail, value);
    }
    part_close(ui);
    kui_row(ui, .key = kui_key("random-buttons"), .gap = 10) {
        part_button(ui, "Done", ID_RANDOM_DONE, 0, PART_PRIMARY,
                    v->stage == RANDOMNESS_TRAINING && v->earned_bits > 0);
        part_button(ui, "Cancel", ID_RANDOM_CANCEL, 0, PART_NORMAL,
                    v->stage == RANDOMNESS_TRAINING);
    }
    part_note(ui, "Only how irregular your input is counts - never which keys. Done (or the "
                  "goal) folds what it earned into a new key at once. Esc stops.");
}

static const char *event_name(uint32_t kind)
{
    switch (kind) {
    case SECURITY_EVENT_LOGIN_OK:         return "Logged in";
    case SECURITY_EVENT_LOGIN_FAILED:     return "Wrong password";
    case SECURITY_EVENT_LOGIN_DELAYED:    return "Tried too soon";
    case SECURITY_EVENT_PASSWORD_CHANGED: return "Password changed";
    case SECURITY_EVENT_EXEC_REFUSED:     return "Program refused";
    case SECURITY_EVENT_POLICY_CHANGED:   return "Places changed";
    case SECURITY_EVENT_STORE_REFUSED:    return "Change refused";
    case SECURITY_EVENT_SERVICE:          return "Security service";
    case SECURITY_EVENT_RECOVERY:         return "Recovery start";
    case SECURITY_EVENT_REPORTED:         return "Reported";
    case SECURITY_EVENT_AGENT:            return "Agent";
    case SECURITY_EVENT_ROOT_DIALOG:      return "Root dialog";
    case SECURITY_EVENT_RUN_AS:           return "Run as";
    case SECURITY_EVENT_MICROPHONE:       return "Microphone";
    case SECURITY_EVENT_CAMERA:           return "Camera";
    case SECURITY_EVENT_ADMIN:            return "System change";
    case SECURITY_EVENT_ACCOUNT:          return "Account";
    case SECURITY_EVENT_NETWORK_REFUSED:  return "Network refused";
    case SECURITY_EVENT_NETWORK_BLOCKED:  return "Network blocked";
    case SECURITY_EVENT_NETWORK_CAPPED:   return "Network cap";
    case SECURITY_EVENT_FIREWALL:         return "Firewall";
    case SECURITY_EVENT_FIREWALL_REFUSED: return "Firewall refused";
    default:                              return "Event";
    }
}

static void view_page(kui_ui *ui)
{
    bool open = (status.flags & SECURITY_STATUS_EXEC_OPEN) != 0;
    bool running = (status.flags & SECURITY_STATUS_SERVICE_RUNNING) != 0;
    bool failed = (status.flags & SECURITY_STATUS_SERVICE_FAILED) != 0;
    bool default_root = (status.flags & SECURITY_STATUS_DEFAULT_ROOT) != 0;
    bool good = have_status && !open && !failed && !default_root;
    const char *line = !have_status   ? "The kernel didn't answer"
                     : open           ? "Execution control is OFF for this start (execpolicy=off)"
                     : failed         ? "The security service failed; the kernel does its work"
                     : default_root   ? "root still has the built-in password"
                                      : "Programs start only from trusted places";
    part_hero(ui, ICON_SECURITY, "Privacy & Security", line, good ? DOT_GOOD : DOT_WARNING);

    /* The pages under it. */
    part_card_open(ui, "more");
    part_action(ui, "Firewall", "What may reach this computer from the network", "Open",
                ID_OPEN, 0, PART_NORMAL, true);
    part_line(ui);
    part_action(ui, "AI and agents", "What agents may do, what they did; pause or stop them",
                "Open", ID_OPEN, 1, PART_NORMAL, true);
    part_close(ui);

    /* Where programs may start from. */
    part_heading(ui, "Programs may start from");
    kui_column(ui, .key = part_anchor_key("Trusted places"), .width = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_CARD), .border = KUI_TOKEN(KUI_C_CARD_BORDER),
               .radius = 8, .name = "Trusted places") {
        part_value(ui, "/bin", "The system's own programs, on the read-only boot image - "
                               "always", NULL);
        for (int i = 0; i < place_count; i++) {
            part_line(ui);
            char detail[96];
            const struct security_place *p = &places[i];
            if (p->device[0] == '\0')
                strlcpy(detail, "In memory", sizeof detail);
            else if (p->volume != 0)
                snprintf(detail, sizeof detail, "On %s, volume %08X%s", p->device, p->volume,
                         (p->flags & SECURITY_ALLOW_REMOVABLE) ? " (a USB stick)" : "");
            else
                snprintf(detail, sizeof detail, "On %s%s", p->device,
                         (p->flags & SECURITY_ALLOW_REMOVABLE) ? " (a USB stick)" : "");
            part_action(ui, p->path, detail, "Remove", ID_REMOVE, i, PART_NORMAL, root);
        }
    }
    if (error[0])
        part_status(ui, error, DOT_DANGER);
    char text[300];
    snprintf(text, sizeof text,
             "Anything else - /tmp, home folders, other disks, USB sticks - is refused "
             "(%u time%s since startup). %s",
             status.exec_refused, status.exec_refused == 1 ? "" : "s",
             root ? "To allow a new place, type 'security allow PATH' in the Terminal."
                  : "Only root can change this ('security allow PATH' in the Terminal).");
    part_note(ui, text);

    /* The service and the store. */
    part_heading(ui, "Security service");
    char service[96], store[FILE_PATH_MAX + 32], restarts[32];
    if (running)
        snprintf(service, sizeof service, "Running (process %ld)", (long)status.service_pid);
    else
        strlcpy(service, failed ? "Stopped: it failed 3 times in a minute" : "Not running",
                sizeof service);
    snprintf(restarts, sizeof restarts, "%u since startup", status.service_restarts);
    if (status.flags & SECURITY_STATUS_STORE)
        snprintf(store, sizeof store, "%s", status.store);
    else
        strlcpy(store, "Memory only (no system disk): forgotten at restart", sizeof store);
    const char *labels[] = { "Service", "Restarts", "Accounts and policy kept in",
                             "Execution control", "root's password" };
    const char *values[] = { service, restarts, store,
                             open ? "Off for this start (execpolicy=off)" : "On",
                             default_root ? "The built-in one - change it on the Accounts page"
                                          : "Changed" };
    part_table(ui, "service", labels, values, 5);

    /* Your own randomness. */
    randomness_view_section(ui, &view, ID_RANDOM_AREA);

    /* The log. */
    part_heading(ui, "Security log");
    if (!root) {
        part_note(ui, "Only root can read the security log.");
    } else if (event_count == 0) {
        part_note(ui, "Nothing has happened yet.");
    } else {
        part_card_open(ui, "log");
        for (int i = event_count - 1; i >= 0; i--) {    /* newest first */
            const struct security_event *e = &events[i];
            char title[96], when[32] = "";
            if (e->time > 0) {
                struct date_time dt;
                time_from_unix(e->time, &dt);
                snprintf(when, sizeof when, "%04d-%02d-%02d %02d:%02d", (int)dt.year, dt.month,
                         dt.day, dt.hour, dt.minute);
            }
            snprintf(title, sizeof title, "%s%s%s", event_name(e->kind),
                     e->subject[0] ? " - " : "", e->subject);
            if (i != event_count - 1)
                part_line(ui);
            char detail[140];
            snprintf(detail, sizeof detail, "%s%s%s", when, when[0] ? "  " : "", e->detail);
            /* keyed by the event's number: rows move down, not repaint */
            kui_column(ui, KUI_KEY_N("event", e->seq), .width = KUI_GROW)
                part_value(ui, title, detail, NULL);
        }
        part_close(ui);
        part_note(ui, "The newest lines. All of it: 'security log' in the Terminal.");
    }
}

static void update(int id, int value, const struct kui_msg *m)
{
    switch (id) {
    case ID_RANDOM_START:
        start_training();
        break;
    case ID_RANDOM_DONE:
        if (view.stage == RANDOMNESS_TRAINING)
            fold();
        break;
    case ID_RANDOM_CANCEL:
        if (view.stage == RANDOMNESS_TRAINING)
            view.stage = RANDOMNESS_CANCELLED;
        break;
    case ID_RANDOM_AREA:
        if (m->what == KUI_WHAT_HOVER || m->what == KUI_WHAT_DRAG || m->what == KUI_WHAT_DOWN)
            trail_add(m->x, m->y);
        else if (m->what == KUI_WHAT_RAW_KEY && m->raw != NULL &&
                 m->raw_size >= sizeof(struct input_event)) {
            const struct input_event *e = m->raw;
            if (e->key == KEY_ESCAPE && e->action != KEY_ACTION_RELEASE &&
                view.stage == RANDOMNESS_TRAINING)
                view.stage = RANDOMNESS_CANCELLED;
        }
        break;
    case ID_OPEN:
        app_show_page(value == 0 ? "security/firewall" : "security/agents");
        break;
    case ID_REMOVE:
        if (value >= 0 && value < place_count) {
            int err = security_disallow(places[value].path);
            if (err == 0)
                error[0] = '\0';
            else if (err == -EPERM)
                strlcpy(error, "Only root may change where programs start from.", sizeof error);
            else
                snprintf(error, sizeof error, "That didn't work: %s.", error_name(err));
            read_all();
        }
        break;
    default:
        break;
    }
}

static void leave(void)
{
    /* Leaving the page stops a training (nothing lost: see the top). */
    if (view.stage == RANDOMNESS_TRAINING)
        view.stage = RANDOMNESS_CANCELLED;
}

const struct page page_security = {
    .name = "Privacy & Security",
    .key = "security",
    .aliases = "privacy",
    .keywords = "Trusted places|Execution control=Trusted places|Allowed places=Trusted places|"
                "Security service|Account store=Security service|Security log|"
                "Events=Security log|Refused programs=Trusted places|"
                "Your own randomness|Random generator=Your own randomness|"
                "Entropy=Your own randomness|Saved seed=Your own randomness|"
                "Add my randomness|Firewall|AI and agents",
    .icon = ICON_SECURITY,
    .enter = enter,
    .view = view_page,
    .update = update,
    .tick = tick,
    .work = work,
    .leave = leave,    .person_only = true,
};

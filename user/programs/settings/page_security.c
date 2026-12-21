/*
 * page_security.c - Security: where programs may start from, the
 * protected security service, and (for root) the security log.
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

enum { ID_REMOVE = 1, ID_RANDOM_START, ID_RANDOM_DONE, ID_RANDOM_CANCEL };

#define TRAIN_H          168        /* the training area's height          */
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
static struct gfx_rect train_area;      /* window coordinates; w 0: none   */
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
        app_redraw();
        return view.stage == RANDOMNESS_FOLDING ? next_look : UINT64_MAX;
    }
    uint32_t before = view.earned_bits;
    bool healthy[2] = { view.source[0].healthy, view.source[1].healthy };
    view.known = read_random();
    update_view();
    if (view.earned_bits >= view.goal_bits)
        fold();
    if (view.earned_bits != before || healthy[0] != view.source[0].healthy ||
        healthy[1] != view.source[1].healthy || view.stage != RANDOMNESS_TRAINING)
        app_redraw();
    next_look = now + TRAIN_LOOK_MS;
    return view.stage == RANDOMNESS_TRAINING || view.stage == RANDOMNESS_FOLDING ? next_look
                                                                                  : UINT64_MAX;
}

/* The pointer in the training area leaves a trail (it is the kernel that
 * hears the movement; the trail only shows the person it is seen). */
static void pointer(int32_t x, int32_t y)
{
    if (view.stage != RANDOMNESS_TRAINING || train_area.w <= 0 ||
        !gfx_rect_contains(train_area, x, y))
        return;
    if (view.trail_count == RANDOMNESS_TRAIL_MAX) {
        memmove(view.trail[0], view.trail[1], sizeof view.trail[0] * (RANDOMNESS_TRAIL_MAX - 1));
        view.trail_count--;
    }
    view.trail[view.trail_count][0] = (int16_t)(x - train_area.x);
    view.trail[view.trail_count][1] = (int16_t)(y - train_area.y);
    view.trail_count++;
    app_redraw();
}

/* While training every key is the person's input to the kernel: none of
 * them works a control (Tab still leaves, Esc cancels). Nothing typed is
 * kept or shown. */
static bool key_press(const struct input_event *e)
{
    if (view.stage != RANDOMNESS_TRAINING)
        return false;
    if (e->key == KEY_TAB)
        return false;
    /* Done and Cancel by the keyboard: Space or Enter on the one Tab
     * reached (shown with its ring) still presses it. */
    bool on_button = controls.focus_visible && (control_focused(ID_RANDOM_DONE, 0) ||
                                                control_focused(ID_RANDOM_CANCEL, 0));
    if (on_button && (e->key == KEY_SPACE || e->key == KEY_ENTER || e->key == KEY_KP_ENTER))
        return false;
    if (e->key == KEY_ESCAPE && e->action != KEY_ACTION_RELEASE) {
        view.stage = RANDOMNESS_CANCELLED;
        return true;
    }
    return true;
}

static void card_text(struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                      const char *text, uint32_t color)
{
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x, y, w, fonts.normal->line_height), text,
                     GFX_ALIGN_LEFT, color);
}

/* A thin bar, accent all the way (no warning colours: full is good). */
static void progress_bar(struct gfx_surface *s, struct gfx_rect r, uint32_t value, uint32_t goal)
{
    gfx_fill_round_rect(s, r, r.h / 2, gfx_rgba(0xFF, 0xFF, 0xFF, 0x18));
    int32_t w = goal == 0 ? 0 : value >= goal ? r.w : (int32_t)((int64_t)r.w * value / goal);
    if (w > 0 && w < r.h)
        w = r.h;
    if (w > 0)
        gfx_fill_round_rect(s, gfx_rect_make(r.x, r.y, w, r.h), r.h / 2, COLOR_ACCENT);
}

int32_t randomness_draw(struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                        const struct randomness_view *v, struct gfx_rect *area)
{
    if (area != NULL)
        *area = gfx_rect_make(0, 0, 0, 0);
    y = draw_heading(s, x, y, w, "Your own randomness");
    if (!v->known) {
        return draw_note(s, x, y, w, "This kernel doesn't say what its random generator is "
                                     "built on.") + GAP_SECTION;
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
    char status_line[96], input_line[64];
    randomness_status_text(&as_now, status_line, sizeof status_line);
    snprintf(input_line, sizeof input_line, "%u bit%s earned since startup", v->input_bits,
             v->input_bits == 1 ? "" : "s");
    struct gfx_rect card = gfx_rect_make(x, y, w, 3 * ROW_H);
    draw_card(s, card);
    draw_row(s, gfx_rect_make(x, y, w, ROW_H), "Random generator", status_line, NULL);
    draw_status_dot(s, (float)(x + w - CARD_PAD - 4), (float)y + ROW_H / 2.0f,
                    v->ready ? COLOR_GOOD : COLOR_WARNING);
    draw_separator(s, x + CARD_PAD, y + ROW_H, w - 2 * CARD_PAD);
    draw_row(s, gfx_rect_make(x, y + ROW_H, w, ROW_H), "Saved seed",
             randomness_seed_text(v->seed_state), NULL);
    draw_separator(s, x + CARD_PAD, y + 2 * ROW_H, w - 2 * CARD_PAD);
    draw_row(s, gfx_rect_make(x, y + 2 * ROW_H, w, ROW_H), "Your input", input_line, NULL);
    y += 3 * ROW_H + GAP_AFTER_CARD;

    const char *why = v->cpu_counted
        ? "The processor's own generator already seeds Kovalen. Your movements and typing are "
          "mixed in on top of it, so even a flaw in the processor's generator would not be "
          "enough to predict your keys."
        : v->cpu_untrusted
        ? "Kovalen was started not to count on the processor's generator "
          "(random.trust_cpu=off), so your movements and typing are what make your keys "
          "unpredictable."
        : "This processor has no generator Kovalen counts on, so your movements and typing are "
          "what make your keys unpredictable.";
    y = draw_note(s, x, y, w, why) + 12;

    char line[160];
    switch (v->stage) {
    case RANDOMNESS_IDLE:
    case RANDOMNESS_CANCELLED:
    case RANDOMNESS_FAILED: {
        if (v->stage == RANDOMNESS_CANCELLED)
            y = draw_note(s, x, y, w, "Stopped without making a new key. Nothing is lost: "
                          "everything you typed and moved was mixed in anyway, and goes into "
                          "the next key the generator makes.") + 10;
        if (v->stage == RANDOMNESS_FAILED) {
            snprintf(line, sizeof line, "No new key was made: %s.",
                     v->error == -EPERM ? "only the person logged in can do this"
                     : v->error == -EACCES ? "an agent may not do this"
                     : error_name(v->error));
            y = draw_note(s, x, y, w, line) + 10;
        }
        const char *label = "Add my randomness";
        int32_t bw = button_width(label);
        ui_button(s, gfx_rect_make(x, y, bw, LOOK_BUTTON_H), ID_RANDOM_START, 0, label,
                  BUTTON_PRIMARY, true);
        anchor_add("Add my randomness", gfx_rect_make(x, y, w, LOOK_BUTTON_H));
        y += LOOK_BUTTON_H + 10;
        y = draw_note(s, x, y, w, "Takes about 20 seconds or more: the kernel counts at most "
                      "4 bits a second from the keyboard and 8 from the mouse, and only for "
                      "input that isn't regular.");
        return y + GAP_SECTION;
    }
    case RANDOMNESS_DONE: {
        struct gfx_rect done = gfx_rect_make(x, y, w, ROW_H);
        draw_card(s, done);
        draw_check_badge(s, (float)(x + CARD_PAD + 9), (float)y + ROW_H / 2.0f, 9.0f);
        snprintf(line, sizeof line, "%u bits your input earned were folded in at once",
                 v->earned_bits);
        draw_row(s, gfx_rect_make(x + 24, y, w - 24, ROW_H), "A new key was made from your input",
                 line, NULL);
        y += ROW_H + GAP_AFTER_CARD;
        const char *label = "Add more";
        int32_t bw = button_width(label);
        ui_button(s, gfx_rect_make(x, y, bw, LOOK_BUTTON_H), ID_RANDOM_START, 0, label,
                  BUTTON_NORMAL, true);
        return y + LOOK_BUTTON_H + GAP_SECTION;
    }
    case RANDOMNESS_TRAINING:
    case RANDOMNESS_FOLDING:
        break;
    }

    /* The training area: a field to move in, the trail, the bar. */
    struct gfx_rect a = gfx_rect_make(x, y, w, TRAIN_H);
    draw_card(s, a);
    struct gfx_rect field = gfx_rect_make(x + CARD_PAD, y + CARD_PAD, w - 2 * CARD_PAD,
                                          TRAIN_H - 2 * CARD_PAD - 30);
    gfx_fill_round_rect(s, field, 8, COLOR_FIELD);
    gfx_draw_round_rect(s, field, 8, 1, COLOR_FIELD_BORDER);
    anchor_add("Training area", a);
    if (area != NULL)
        *area = field;
    if (v->trail_count == 0) {
        gfx_draw_text_in(s, fonts.normal, field,
                         "Move the mouse here, and type anything - the keys go nowhere",
                         GFX_ALIGN_CENTER, COLOR_TEXT_3);
    } else {
        struct gfx_rect saved = s->clip;
        s->clip = gfx_rect_intersect(saved, field);
        for (int i = 1; i < v->trail_count; i++) {
            /* Older parts fainter. */
            uint32_t alpha = (uint32_t)(0x30 + 0xC0 * i / v->trail_count);
            gfx_draw_line_smooth(s, (float)(field.x + v->trail[i - 1][0]),
                                 (float)(field.y + v->trail[i - 1][1]),
                                 (float)(field.x + v->trail[i][0]),
                                 (float)(field.y + v->trail[i][1]), 2.0f,
                                 gfx_rgba(0x2D, 0x7D, 0xD2, alpha));
        }
        const int16_t *last = v->trail[v->trail_count - 1];
        gfx_fill_circle(s, (float)(field.x + last[0]), (float)(field.y + last[1]), 4.0f,
                        COLOR_ACCENT);
        s->clip = saved;
    }
    int32_t by = field.y + field.h + 12;
    if (v->stage == RANDOMNESS_FOLDING)
        snprintf(line, sizeof line, "%u of %u bits - making the new key...", v->earned_bits,
                 v->goal_bits);
    else
        snprintf(line, sizeof line, "%u of %u bits earned", v->earned_bits, v->goal_bits);
    card_text(s, field.x, by - 2, field.w / 2, line, COLOR_TEXT);
    if (v->stage == RANDOMNESS_TRAINING && v->seconds_left > 0) {
        snprintf(line, sizeof line, "at least %u s more", v->seconds_left);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(field.x + field.w / 2, by - 2,
                                                         field.w / 2, fonts.normal->line_height),
                         line, GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    }
    progress_bar(s, gfx_rect_make(field.x, by + fonts.normal->line_height + 2, field.w, 6),
                 v->earned_bits, v->goal_bits);
    y += TRAIN_H + GAP_AFTER_CARD;

    /* Each source: its health, what it earned, its cap. */
    static const char *const names[2] = { "Keyboard", "Mouse" };
    card = gfx_rect_make(x, y, w, 2 * ROW_H);
    draw_card(s, card);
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
            draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
        draw_row(s, gfx_rect_make(x, y, w, ROW_H), names[i], detail, value);
        y += ROW_H;
    }
    y += GAP_AFTER_CARD;
    int32_t bw = button_width("Done");
    ui_button(s, gfx_rect_make(x, y, bw, LOOK_BUTTON_H), ID_RANDOM_DONE, 0, "Done",
              BUTTON_PRIMARY, v->stage == RANDOMNESS_TRAINING && v->earned_bits > 0);
    int32_t cw = button_width("Cancel");
    ui_button(s, gfx_rect_make(x + bw + 10, y, cw, LOOK_BUTTON_H), ID_RANDOM_CANCEL, 0, "Cancel",
              BUTTON_NORMAL, v->stage == RANDOMNESS_TRAINING);
    y += LOOK_BUTTON_H + 10;
    y = draw_note(s, x, y, w, "Only how irregular your input is counts - never which keys. "
                  "Done (or the goal) folds what it earned into a new key at once.");
    return y + GAP_SECTION;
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
    case SECURITY_EVENT_ACCOUNT:          return "Account";
    case SECURITY_EVENT_NETWORK_REFUSED:  return "Network refused";
    case SECURITY_EVENT_NETWORK_BLOCKED:  return "Network blocked";
    case SECURITY_EVENT_NETWORK_CAPPED:   return "Network cap";
    case SECURITY_EVENT_FIREWALL:         return "Firewall";
    case SECURITY_EVENT_FIREWALL_REFUSED: return "Firewall refused";
    default:                              return "Event";
    }
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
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
    y = draw_hero(s, x, y, w, ICON_SECURITY, "Security", line, good ? COLOR_GOOD : COLOR_WARNING);
    y += GAP_SECTION - GAP_AFTER_CARD;

    /* Where programs may start from. */
    y = draw_heading(s, x, y, w, "Programs may start from");
    int rows = 1 + place_count;
    struct gfx_rect card = gfx_rect_make(x, y, w, rows * ROW_H);
    draw_card(s, card);
    anchor_add("Trusted places", card);
    draw_row(s, gfx_rect_make(x, y, w, ROW_H), "/bin",
             "The system's own programs, on the read-only boot image - always", NULL);
    y += ROW_H;
    for (int i = 0; i < place_count; i++) {
        draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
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
        int32_t bw = button_width("Remove");
        draw_row(s, gfx_rect_make(x, y, w - bw - 20, ROW_H), p->path, detail, NULL);
        ui_button(s, gfx_rect_make(x + w - CARD_PAD - bw, y + (ROW_H - LOOK_BUTTON_H) / 2, bw,
                                   LOOK_BUTTON_H),
                  ID_REMOVE, i, "Remove", BUTTON_NORMAL, root);
        y += ROW_H;
    }
    y += GAP_AFTER_CARD;
    if (error[0])
        y = draw_note(s, x, y, w, error) + 8;
    char text[300];
    snprintf(text, sizeof text,
             "Anything else - /tmp, home folders, other disks, USB sticks - is refused "
             "(%u time%s since startup). %s",
             status.exec_refused, status.exec_refused == 1 ? "" : "s",
             root ? "To allow a new place, type 'security allow PATH' in the Terminal."
                  : "Only root can change this ('security allow PATH' in the Terminal).");
    y = draw_note(s, x, y, w, text) + GAP_SECTION;

    /* The service and the store. */
    y = draw_heading(s, x, y, w, "Security service");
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
                             default_root ? "The built-in one - change it on the Users page"
                                          : "Changed" };
    anchor_add("Security service", gfx_rect_make(x, y, w, 40));
    y = draw_table(s, x, y, w, labels, values, 5) + GAP_SECTION;

    /* Your own randomness. */
    y = randomness_draw(s, x, y, w, &view, &train_area);

    /* The log. */
    y = draw_heading(s, x, y, w, "Security log");
    anchor_add("Security log", gfx_rect_make(x, y, w, 40));
    if (!root) {
        y = draw_note(s, x, y, w, "Only root can read the security log.") + 8;
    } else if (event_count == 0) {
        y = draw_note(s, x, y, w, "Nothing has happened yet.") + 8;
    } else {
        card = gfx_rect_make(x, y, w, event_count * ROW_H);
        draw_card(s, card);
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
                draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
            char detail[140];
            snprintf(detail, sizeof detail, "%s%s%s", when, when[0] ? "  " : "", e->detail);
            draw_row(s, gfx_rect_make(x, y, w, ROW_H), title, detail, NULL);
            y += ROW_H;
        }
        y += GAP_AFTER_CARD;
        y = draw_note(s, x, y, w, "The newest lines. All of it: 'security log' in the "
                      "Terminal.") + 8;
    }
    return y - area.y;
}

static void activate(int id, int value)
{
    if (id == ID_RANDOM_START) {
        start_training();
    } else if (id == ID_RANDOM_DONE && view.stage == RANDOMNESS_TRAINING) {
        fold();
    } else if (id == ID_RANDOM_CANCEL && view.stage == RANDOMNESS_TRAINING) {
        view.stage = RANDOMNESS_CANCELLED;
    } else if (id == ID_REMOVE && value >= 0 && value < place_count) {
        int err = security_disallow(places[value].path);
        if (err == 0)
            error[0] = '\0';
        else if (err == -EPERM)
            strlcpy(error, "Only root may change where programs start from.", sizeof error);
        else
            snprintf(error, sizeof error, "That didn't work: %s.", error_name(err));
        read_all();
    }
    app_redraw();
}

const struct page page_security = {
    .name = "Security",
    .key = "security",
    .keywords = "Trusted places|Execution control=Trusted places|Allowed places=Trusted places|"
                "Security service|Account store=Security service|Security log|"
                "Events=Security log|Refused programs=Trusted places|"
                "Your own randomness|Random generator=Your own randomness|"
                "Entropy=Your own randomness|Saved seed=Your own randomness|"
                "Add my randomness",
    .icon = ICON_SECURITY,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .key_press = key_press,
    .tick = tick,
    .work = work,
    .pointer = pointer,
};

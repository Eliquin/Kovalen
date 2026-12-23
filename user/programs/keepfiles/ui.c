/*
 * keepfiles/ui.c - the screens of "Keep your files on this stick?" and
 * what each control does (Kovalen UI's view and update).
 *
 * The look is the reference look the window had before its move (TK7):
 * a round badge and a title, the text in the second grey, the size in a
 * card with a slider, the buttons at the bottom right, at least 96 points
 * wide. The body is in a scroll container, so a larger text size
 * (Settings > Accessibility) still fits the fixed window.
 *
 * KEYBOARD (kui's own): Tab / Shift+Tab the controls, Enter or Space
 * presses the focused one, Left / Right / Home / End move the slider,
 * Enter in the password box starts. Esc is "Not now" / "Cancel" on the
 * offer, "Back" from the password, "Close" at the end. Each screen puts
 * the keyboard on its main control.
 *
 * Every message is the person's, or our own timer's: anything else (an
 * agent's, should one get past KUI_PERSON_ONLY) is dropped here as well.
 */
#include "keepfiles.h"

#define PAD       24
#define BUTTON_H  30
#define BUTTON_MIN 96

struct kf_app kf;

void kf_wipe(void *p, size_t n)
{
    volatile char *v = p;
    for (size_t i = 0; i < n; i++)
        v[i] = 0;
}

static void say(const char *format, const char *word)
{
    program_log(LOG_INFO, format, word);
}

/* "1.9 GB", "512 MB": sizes as people read them. */
static void size_words(uint64_t sectors, char *out, size_t size)
{
    uint64_t mib = sectors / KF_MIB;
    if (mib >= 1024)
        snprintf(out, size, "%llu.%llu GB", (unsigned long long)(mib / 1024),
                 (unsigned long long)(mib % 1024 * 10 / 1024));
    else
        snprintf(out, size, "%llu MB", (unsigned long long)mib);
}

/* --------------------------------------------------------------- ids -- */

static kui_id top_id(void)
{
    return kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("keepfiles"));
}

static kui_id body_id(void)
{
    return kui_child_id(kui_child_id(top_id(), kui_key("body")), kui_key("content"));
}

kui_id kf_button_id(const char *key)
{
    return kui_child_id(kui_child_id(top_id(), kui_key("buttons")), kui_key(key));
}

kui_id kf_slider_id(void)
{
    return kui_child_id(kui_child_id(body_id(), kui_key("card")), kui_key("size"));
}

kui_id kf_password_id(void)
{
    return kui_child_id(body_id(), kui_key("password"));
}

kui_id kf_key_id(void)
{
    return kui_child_id(kui_child_id(body_id(), kui_key("key-card")), kui_key("key"));
}

/* ------------------------------------------------------------ the size -- */

bool kf_has_slider(void)
{
    return kf.info.state == DISK_KEEP_FREE && kf.info.free_sectors > kf.info.min_sectors &&
           kf.info.min_sectors > 0;
}

/* A step of the slider's keys: a fortieth of the range, at least 64 MB. */
uint64_t kf_size_step(void)
{
    uint64_t span = kf.info.free_sectors - kf.info.min_sectors;
    uint64_t s = span / 40 / KF_MIB * KF_MIB;
    return s < 64 * KF_MIB ? 64 * KF_MIB : s;
}

static void set_size(uint64_t sectors)
{
    if (sectors < kf.info.min_sectors)
        sectors = kf.info.min_sectors;
    if (sectors > kf.info.free_sectors)
        sectors = kf.info.free_sectors;
    kf.size = sectors / KF_MIB * KF_MIB;
}

/* The slider counts MiB; a stick of more than 2^31 MiB (2 PiB) is not
 * offered a slider, only all of it. */
static bool slider_fits(void)
{
    return kf.info.free_sectors / KF_MIB <= INT32_MAX;
}

/* ------------------------------------------------------------ screens -- */

/* The kernel's strings end in a NUL whatever it handed over: a printed
 * field never runs into the next one (the kernel is trusted, but a
 * window that prints its words needs no trust to be safe). */
#define KF_END(field) ((field)[sizeof(field) - 1] = '\0')

void kf_end_info(struct disk_keep_info *info)
{
    KF_END(info->disk);
    KF_END(info->device);
    KF_END(info->existing_what);
    KF_END(info->why);
}

void kf_end_status(struct disk_keep_status *st)
{
    KF_END(st->device);
    KF_END(st->phase);
    KF_END(st->message);
    KF_END(st->recovery_key);
}

/* Following the setup: the program's own timer, running exactly while
 * the working screen shows. Whatever leads there (Start, a setup found
 * running at the window's start, Try again or "Ask at login again" when
 * another program started one) starts it, and leaving stops it. If the
 * timer can't start, the window says so and lets itself be closed: it
 * never stays on a screen nothing moves on. */
static void start_polling(void)
{
    if (kf.kui == NULL || kf.poll_timer > 0)
        return;
    int id = kui_timer_start(kf.kui, KF_MSG_POLL, KF_POLL_MS, true);
    kf.poll_timer = id > 0 ? id : 0;
    kf.poll_failed = id <= 0;
    if (kf.poll_failed)
        snprintf(kf.error, sizeof kf.error, "The setup runs, but this window can't follow it "
                 "(%s). Settings > Storage shows it; this window can be closed.",
                 error_name(id < 0 ? id : -EIO));
}

static void stop_polling(void)
{
    if (kf.poll_timer > 0 && kf.kui != NULL)
        (void)kui_timer_stop(kf.kui, kf.poll_timer);
    kf.poll_timer = 0;
    kf.poll_failed = false;
}

void kf_go(enum kf_screen screen)
{
    kf.screen = screen;
    kf.notice[0] = '\0';
    if (screen == KF_WORKING)
        start_polling();
    else
        stop_polling();
    if (kf.kui == NULL)
        return;
    const char *focus = NULL;
    switch (screen) {
    case KF_ASK:      focus = "set-up"; break;
    case KF_KEY:      focus = "wrote"; break;
    case KF_DONE:     focus = "close"; break;
    case KF_FAILED:   focus = "close"; break;
    case KF_CANT:     focus = "close"; break;
    case KF_PASSWORD:
        (void)kui_focus_soon(kui_app_ui(kf.kui), kf_password_id());
        return;
    case KF_WORKING:  return;
    }
    (void)kui_focus_soon(kui_app_ui(kf.kui), kf_button_id(focus));
}

void kf_first_screen(void)
{
    bool setup = kf.info.state == DISK_KEEP_FREE || kf.info.state == DISK_KEEP_EXISTING;
    if (kf.key[0] != '\0')
        kf_go(KF_KEY);              /* a setup that finished while away */
    else if (kf.info.flags & DISK_KEEP_RUNNING)
        kf_go(KF_WORKING);
    else if (setup && !(kf.info.flags & (DISK_KEEP_READ_ONLY | DISK_KEEP_IN_USE)))
        kf_go(KF_ASK);
    else {
        if (setup && (kf.info.flags & DISK_KEEP_IN_USE))
            snprintf(kf.info.why, sizeof kf.info.why, "%s is in use (mounted). Unmount it "
                     "in Disks first, then come back here.", kf.info.device);
        kf_go(KF_CANT);
    }
}

/* -------------------------------------------------------------- view -- */

/* A button as the window drew them before: its label and 16 points a
 * side, at least 96 points. */
static int32_t button_w(kui_ui *ui, const char *label)
{
    int32_t w = gfx_text_width(kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100), label) + 32;
    return w < BUTTON_MIN ? BUTTON_MIN : w;
}

static void button(kui_ui *ui, const char *key, const char *label, uint32_t msg,
                   enum kui_button_style variant, bool enabled)
{
    kui_button(ui, label, .key = kui_key(key), .msg = msg, .variant = variant,
               .width = KUI_FIXED(button_w(ui, label)), .height = KUI_FIXED(BUTTON_H),
               .flags = enabled ? 0 : KUI_DISABLED);
}

static void title(kui_ui *ui, const char *text, enum kui_badge_style badge)
{
    kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .height = KUI_FIXED(36), .gap = 14,
            .align_y = KUI_CENTER) {
        kui_badge(ui, "", KUI_KEY("sign"), .variant = badge, .width = KUI_FIXED(36),
                  .height = KUI_FIXED(36));
        kui_text(ui, text, KUI_KEY("title"), .width = KUI_GROW, .height = KUI_FIXED(28),
                 .font = KUI_FONT(KUI_F_TITLE));
    }
}

static void paragraph(kui_ui *ui, const char *text, enum kui_color_token color)
{
    kui_text(ui, text, .width = KUI_GROW, .height = KUI_FIT, .flags = KUI_WRAP,
             .color = KUI_TOKEN(color));
}

/* What went wrong, and why the X didn't close the window. */
static void messages(kui_ui *ui)
{
    if (kf.error[0] != '\0')
        paragraph(ui, kf.error, KUI_C_DANGER);
    if (kf.notice[0] != '\0')
        paragraph(ui, kf.notice, KUI_C_WARNING);
}

static void view_ask(kui_ui *ui)
{
    const struct disk_keep_info *k = &kf.info;
    bool finish = k->state == DISK_KEEP_EXISTING && (k->flags & DISK_KEEP_UNFINISHED);
    char text[400], free[24], chosen[24], existing[24];
    size_words(k->free_sectors, free, sizeof free);
    size_words(kf.size, chosen, sizeof chosen);
    size_words(k->existing_sectors, existing, sizeof existing);
    if (finish)
        snprintf(text, sizeof text, "Setting up the encrypted space on this USB stick was cut "
                 "short (the power went off?). Kovalen can finish it now on %s (%s): your "
                 "files, settings and accounts are then kept when you restart.", k->device,
                 existing);
    else if (k->state == DISK_KEEP_EXISTING)
        snprintf(text, sizeof text, "Kovalen can make %s (%s, %s), the partition after its "
                 "own on this USB stick, an encrypted space, so your files, settings and "
                 "accounts are kept when you restart. Everything on %s now is erased.",
                 k->device, existing, k->existing_what, k->device);
    else
        snprintf(text, sizeof text, "Kovalen can make an encrypted space on this USB stick, "
                 "so your files, settings and accounts are kept when you restart. Kovalen's "
                 "own partitions on the stick don't change.");
    paragraph(ui, text, KUI_C_TEXT_2);

    if (k->state == DISK_KEEP_FREE) {
        kui_card(ui, KUI_KEY("card"), .width = KUI_GROW, .gap = 6) {
            snprintf(text, sizeof text, "Free space on the stick: %s", free);
            kui_text(ui, text, KUI_KEY("free"), .width = KUI_GROW, .height = KUI_FIXED(18),
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
            snprintf(text, sizeof text, "Size of the space: %s", chosen);
            kui_text(ui, text, KUI_KEY("chosen"), .width = KUI_GROW, .height = KUI_FIXED(18),
                     .font = KUI_FONT(KUI_F_STRONG));
            if (kf_has_slider() && slider_fits()) {
                char lo[24];
                size_words(k->min_sectors, lo, sizeof lo);
                kui_slider(ui, KUI_KEY("size"), .msg = KF_MSG_SIZE,
                           .value = (int32_t)(kf.size / KF_MIB),
                           .min = (int32_t)(k->min_sectors / KF_MIB),
                           .max = (int32_t)(k->free_sectors / KF_MIB),
                           .step = (int32_t)(kf_size_step() / KF_MIB),
                           .width = KUI_GROW, .height = KUI_FIXED(28),
                           .name = "Size of the encrypted space, in MB");
                kui_row(ui, KUI_KEY("ends"), .width = KUI_GROW, .height = KUI_FIXED(14)) {
                    kui_text(ui, lo, KUI_KEY("least"), .width = KUI_FIT, .height = KUI_GROW,
                             .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
                    kui_box(ui, .width = KUI_GROW);
                    kui_text(ui, "all of it", KUI_KEY("most"), .width = KUI_FIT,
                             .height = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
                             .color = KUI_TOKEN(KUI_C_TEXT_3));
                }
            }
        }
    }
    paragraph(ui, "Root's password opens the space at every start; you get a recovery key "
              "for when every password is forgotten.", KUI_C_TEXT_3);
    messages(ui);
}

static void buttons_ask(kui_ui *ui)
{
    const struct disk_keep_info *k = &kf.info;
    bool finish = k->state == DISK_KEEP_EXISTING && (k->flags & DISK_KEEP_UNFINISHED);
    if (kf.login) {
        button(ui, "never", "Don't ask again", KF_MSG_NEVER, KUI_BUTTON_FLAT, true);
        button(ui, "not-now", "Not now", KF_MSG_NOT_NOW, KUI_BUTTON_NORMAL, true);
    } else {
        button(ui, "not-now", "Cancel", KF_MSG_NOT_NOW, KUI_BUTTON_NORMAL, true);
    }
    button(ui, "set-up", finish ? "Finish" : "Set up", KF_MSG_SET_UP, KUI_BUTTON_PRIMARY, true);
}

static void view_password(kui_ui *ui)
{
    paragraph(ui, "Type root's password - the one you chose at this login - to start. It "
              "becomes the key that opens your files.", KUI_C_TEXT_2);
    kui_password(ui, kf.password, KUI_KEY("password"), .msg = KF_MSG_PASSWORD,
                 .max_length = KF_PASSWORD_MAX, .width = KUI_GROW, .height = KUI_FIXED(30),
                 .placeholder = "root's password", .name = "Root's password");
    messages(ui);
    paragraph(ui, "Setting up takes a minute or two. Keep the stick plugged in.", KUI_C_TEXT_3);
}

static void view_working(kui_ui *ui)
{
    static const char *const steps[] = {
        "Making a partition after Kovalen's own",
        "Making the encrypted space and moving your files into it",
    };
    for (uint32_t i = 0; i < 2; i++) {
        bool done = kf.status.step > i + 1, now = kf.status.step == i + 1;
        kui_row(ui, .key = kui_key_n("step", i), .width = KUI_GROW, .height = KUI_FIXED(20),
                .gap = 10, .align_y = KUI_CENTER) {
            if (now)
                kui_spinner(ui, KUI_KEY("busy"), .width = KUI_FIXED(18),
                            .height = KUI_FIXED(18));   /* kui turns it */
            else if (done)
                kui_mark(ui, KUI_KEY("done"), .mark = KUI_MARK_CHECK, .width = KUI_FIXED(18),
                         .height = KUI_FIXED(18), .color = KUI_TOKEN(KUI_C_GOOD));
            else
                kui_box(ui, .width = KUI_FIXED(18), .height = KUI_FIXED(18));
            kui_text(ui, steps[i], .width = KUI_GROW, .height = KUI_GROW,
                     .font = KUI_FONT(now ? KUI_F_STRONG : KUI_F_BODY),
                     .color = KUI_TOKEN(done || now ? KUI_C_TEXT : KUI_C_TEXT_3));
        }
    }
    kui_box(ui, .height = KUI_FIXED(2));
    if (kf.status.phase[0] != '\0')
        paragraph(ui, kf.status.phase, KUI_C_TEXT_3);
    paragraph(ui, "Don't take the stick out or switch the computer off. If it is cut short "
              "anyway, the stick still starts, and Kovalen offers to finish.", KUI_C_TEXT_2);
    messages(ui);
}

/* The recovery key: drawn, never given as text, so it is on the screen
 * for the person and in no meaning tree an agent reads. */
static void paint_key(void *user, struct gfx_surface *s, struct gfx_rect r,
                      const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    gfx_draw_text_in(s, gfx_font_get(GFX_FONT_MONO, kui_scaled(18, scale)), r, kf.key,
                     GFX_ALIGN_CENTER, kui_theme_color(theme, KUI_C_TEXT));
}

static struct kui_painter key_painter = { .paint = paint_key };

static void view_key(kui_ui *ui)
{
    paragraph(ui, "If every password is forgotten, only this key opens your files: log in as "
              "root with it as the password. Write it down now and keep it away from this "
              "computer. It is shown only this once.", KUI_C_TEXT_2);
    key_painter.version = kf.key_version;
    kui_card(ui, KUI_KEY("key-card"), .width = KUI_GROW, .height = KUI_FIXED(56)) {
        kui_custom(ui, KUI_KEY("key"), .width = KUI_GROW, .height = KUI_GROW,
                   .painter = &key_painter,
                   .name = "The recovery key, shown on the screen only");
    }
    messages(ui);
}

static void view_done(kui_ui *ui)
{
    paragraph(ui, kf.status.message, KUI_C_TEXT);
    if (kf.key_elsewhere)
        paragraph(ui, "The recovery key was shown by another program (it is handed out only "
                  "once). If nobody wrote it down, 'homes recovery-key' as root makes a new "
                  "one.", KUI_C_WARNING);
    paragraph(ui, "From now on, each start asks for a password at the login, which opens the "
              "encrypted space: root's, or that of anyone who has logged in since. Without "
              "it, nobody can read the stick.", KUI_C_TEXT_2);
    paragraph(ui, "Start Kovalen as usual: what you change is kept on this space at every "
              "start. The rest of the stick and every other disk stay read-only. "
              "Settings > Storage shows the space.", KUI_C_TEXT_3);
}

static void view_failed(kui_ui *ui)
{
    paragraph(ui, kf.status.message, KUI_C_TEXT);
    paragraph(ui, "The stick still starts as before. Settings > Storage can try again.",
              KUI_C_TEXT_2);
    messages(ui);
}

static void view_cant(kui_ui *ui)
{
    paragraph(ui, kf.info.why[0] ? kf.info.why : "Nothing can be set up here.", KUI_C_TEXT_2);
    if (kf.info.flags & DISK_KEEP_DECLINED)
        paragraph(ui, "Root's login doesn't offer it (\"Don't ask again\").", KUI_C_TEXT_3);
    messages(ui);
}

void kf_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    int32_t w = KF_WINDOW_W, h = KF_WINDOW_H;
    kui_frame_points(ui, &w, &h);
    static const char *const titles[] = {
        [KF_ASK] = "Keep your files on this stick?", [KF_PASSWORD] = "Root's password",
        [KF_WORKING] = "Setting up...", [KF_KEY] = "Write down your recovery key",
        [KF_DONE] = "Done", [KF_FAILED] = "It didn't work",
    };
    static const enum kui_badge_style badges[] = {
        [KF_ASK] = KUI_BADGE_QUESTION, [KF_PASSWORD] = KUI_BADGE_INFO,
        [KF_WORKING] = KUI_BADGE_INFO, [KF_KEY] = KUI_BADGE_WARNING,
        [KF_DONE] = KUI_BADGE_INFO, [KF_FAILED] = KUI_BADGE_ERROR, [KF_CANT] = KUI_BADGE_INFO,
    };
    const char *head = titles[kf.screen];
    if (kf.screen == KF_ASK && kf.info.state == DISK_KEEP_EXISTING &&
        (kf.info.flags & DISK_KEEP_UNFINISHED))
        head = "Finish keeping your files?";
    else if (kf.screen == KF_CANT)
        head = kf.info.state == DISK_KEEP_DONE ? "Your files are kept"
                                               : "Keeping files on this stick";

    /* The whole window is the person's (docs/AGENTS.md): no agent acts in
     * it, and the meaning tree says so. */
    kui_column(ui, KUI_KEY("keepfiles"), .width = KUI_FIXED(w), .height = KUI_FIXED(h),
               .pad = KUI_EDGES(PAD), .gap = 20, .flags = KUI_PERSON_ONLY,
               .name = "Keep your files on this stick") {
        title(ui, head, badges[kf.screen]);
        kui_scroll(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW) {
            kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .gap = 12) {
                switch (kf.screen) {
                case KF_ASK:      view_ask(ui); break;
                case KF_PASSWORD: view_password(ui); break;
                case KF_WORKING:  view_working(ui); break;
                case KF_KEY:      view_key(ui); break;
                case KF_DONE:     view_done(ui); break;
                case KF_FAILED:   view_failed(ui); break;
                case KF_CANT:     view_cant(ui); break;
                }
            }
        }
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(BUTTON_H),
                .gap = 10, .align_x = KUI_END) {
            switch (kf.screen) {
            case KF_ASK:
                buttons_ask(ui);
                break;
            case KF_PASSWORD:
                button(ui, "back", "Back", KF_MSG_BACK, KUI_BUTTON_NORMAL, true);
                button(ui, "start", "Start", KF_MSG_START, KUI_BUTTON_PRIMARY,
                       kf.password[0] != '\0');
                break;
            case KF_WORKING:
                if (kf.poll_timer == 0)     /* it can't follow the setup */
                    button(ui, "close", "Close", KF_MSG_FINISHED, KUI_BUTTON_NORMAL, true);
                break;
            case KF_KEY:
                button(ui, "wrote", "I wrote it down", KF_MSG_WROTE, KUI_BUTTON_PRIMARY, true);
                break;
            case KF_DONE:
                button(ui, "close", "Close", KF_MSG_FINISHED, KUI_BUTTON_PRIMARY, true);
                break;
            case KF_FAILED:
                button(ui, "close", "Close", KF_MSG_FINISHED, KUI_BUTTON_NORMAL, true);
                button(ui, "retry", "Try again", KF_MSG_RETRY, KUI_BUTTON_PRIMARY, true);
                break;
            case KF_CANT:
                if (kf.info.flags & DISK_KEEP_DECLINED)
                    button(ui, "ask-again", "Ask at login again", KF_MSG_ASK_AGAIN,
                           KUI_BUTTON_NORMAL, true);
                button(ui, "close", "Close", KF_MSG_FINISHED, KUI_BUTTON_PRIMARY, true);
                break;
            }
        }
    }
}

/* ------------------------------------------------------------ update -- */

static void wipe_password(void)
{
    kf_wipe(kf.password, sizeof kf.password);
}

static void wipe_key(void)
{
    kf_wipe(kf.key, sizeof kf.key);
    kf_wipe(kf.status.recovery_key, sizeof kf.status.recovery_key);
    kf.key_version++;
}

static void quit(void)
{
    stop_polling();
    wipe_password();
    wipe_key();
    if (kf.kui != NULL)
        kui_quit(kf.kui, 0);
}

static void load_info(void)
{
    if (kf.be->info(&kf.info, false) < 0)
        memset(&kf.info, 0, sizeof kf.info);
    kf_end_info(&kf.info);
    if (kf.size == 0 || kf.size > kf.info.free_sectors || kf.size < kf.info.min_sectors)
        kf.size = kf.info.free_sectors;
}

/* The kernel's answer to START, in words. */
static void start_failed(int err)
{
    switch (err) {
    case -EACCES:
        snprintf(kf.error, sizeof kf.error, "That is not root's password.");
        say("Keep files: the password was refused%s", "");
        break;
    case -EAGAIN:
        snprintf(kf.error, sizeof kf.error, "Too many wrong passwords: wait a little, then "
                 "try again.");
        break;
    case -EBUSY:
        snprintf(kf.error, sizeof kf.error, "A setup is running already (Settings > Storage "
                 "shows it).");
        break;
    case -EROFS:
        snprintf(kf.error, sizeof kf.error, "The stick can't be written now, so nothing was "
                 "changed.");
        break;
    case -EPERM:
        snprintf(kf.error, sizeof kf.error, "Only root can set this up.");
        break;
    case -EIO:
        snprintf(kf.error, sizeof kf.error, "Kovalen's account service didn't answer, so the "
                 "password couldn't be checked. Try again in a moment.");
        break;
    case -ENODEV:
    case -EEXIST:
    case -ENOSPC:
        /* the stick changed since the window looked: say so, look again */
        snprintf(kf.error, sizeof kf.error, "The stick changed since this window looked at it "
                 "(%s), so nothing was done. Here is what it can do now.",
                 err == -EEXIST ? "the space is set up or taken already"
                 : err == -ENOSPC ? "the free space is smaller" : "it is no longer there");
        break;
    default:
        snprintf(kf.error, sizeof kf.error, "Can't start: %s.", error_name(err));
        break;
    }
}

static void start(void)
{
    if (kf.password[0] == '\0') {
        snprintf(kf.error, sizeof kf.error, "Type root's password first.");
        return;
    }
    struct disk_keep_request req;
    memset(&req, 0, sizeof req);
    req.use_existing = kf.info.state == DISK_KEEP_EXISTING;
    req.sectors = req.use_existing ? 0 : kf.size;
    size_t n = strnlen(kf.password, sizeof kf.password);
    if (n >= sizeof req.password)
        n = sizeof req.password - 1;
    memcpy(req.password, kf.password, n);
    int err = kf.be->start(&req);
    kf_wipe(&req, sizeof req);
    wipe_password();
    if (err < 0) {
        start_failed(err);
        if (err == -ENODEV || err == -EEXIST || err == -ENOSPC) {
            load_info();            /* the facts again, the error kept */
            kf_first_screen();
            return;
        }
        (void)kui_focus_soon(kui_app_ui(kf.kui), kf_password_id());
        return;
    }
    kf.error[0] = '\0';
    memset(&kf.status, 0, sizeof kf.status);
    kf.status.step = 1;
    kf_go(KF_WORKING);
    say("Keep files: the window started the setup%s", "");
}

static void poll_status(void)
{
    struct disk_keep_status st;
    if (kf.be->status(&st) < 0)
        return;                     /* the next tick asks again */
    kf_end_status(&st);
    kf.status = st;
    kf_wipe(kf.status.recovery_key, sizeof kf.status.recovery_key);
    if (st.state == DISK_KEEP_FINISHED && st.recovery_key[0] != '\0') {
        strlcpy(kf.key, st.recovery_key, sizeof kf.key);
        kf.key_version++;
        kf.key_elsewhere = false;
        kf_go(KF_KEY);
        say("Keep files: the window shows the recovery key%s", "");
    } else if (st.state == DISK_KEEP_FINISHED) {
        /* The kernel hands the key out once, and another program (`homes
         * setup`, a second window) took it: no blank key card. */
        kf.key_elsewhere = true;
        kf_go(KF_DONE);
        say("Keep files: done, the recovery key was handed out elsewhere%s", "");
    } else if (st.state == DISK_KEEP_FAILED) {
        kf_go(KF_FAILED);
        say("Keep files: the window says it failed: %s", st.message);
    }
    kf_wipe(&st, sizeof st);
}

static void take_password(const struct kui_msg *m)
{
    wipe_password();
    if (m->text == NULL)
        return;
    size_t n = m->text_len < KF_PASSWORD_MAX ? m->text_len : KF_PASSWORD_MAX;
    memcpy(kf.password, m->text, n);
    kf.password[n] = '\0';
    kf.error[0] = '\0';
}

static void not_now(void)
{
    if (kf.login) {
        (void)kf.be->choose(DISK_KEEP_NOT_NOW);
        say("Keep files: the window closed with \"Not now\"%s", "");
    }
    quit();
}

/* The window's X: closes, except while the setup runs or the key shows -
 * then the window says why it stays. */
static void close_asked(void)
{
    switch (kf.screen) {
    case KF_WORKING:
        if (kf.poll_timer == 0) {   /* nothing follows it here: let it go */
            quit();
            return;
        }
        snprintf(kf.notice, sizeof kf.notice, "The setup goes on whatever this window does; "
                 "it stays open to show the recovery key at the end.");
        return;
    case KF_KEY:
        snprintf(kf.notice, sizeof kf.notice, "The key is shown only this once: write it "
                 "down, then press \"I wrote it down\".");
        return;
    case KF_ASK:
        not_now();
        return;
    default:
        quit();
        return;
    }
}

static void escape(void)
{
    switch (kf.screen) {
    case KF_ASK:      not_now(); break;
    case KF_PASSWORD:
        wipe_password();
        kf.error[0] = '\0';
        kf_go(KF_ASK);
        break;
    case KF_DONE: case KF_FAILED: case KF_CANT:
        quit();
        break;
    case KF_WORKING:
        if (kf.poll_timer == 0)
            quit();
        break;
    default:
        break;
    }
}

void kf_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)app;
    (void)state;
    (void)user;
    if (m->msg == KF_MSG_POLL) {
        if (m->source == KUI_SOURCE_PROGRAM && kf.screen == KF_WORKING)
            poll_status();
        return;
    }
    if (m->source != KUI_SOURCE_PERSON)
        return;                     /* the person's window, nobody else's */
    switch (m->msg) {
    case KF_MSG_KEYS:
        if (m->what == KUI_WHAT_KEY && m->value == KUI_KEY_ESCAPE)
            escape();
        break;
    case KF_MSG_CLOSE:
        close_asked();
        break;
    case KF_MSG_SET_UP:
        if (kf.screen == KF_ASK) {
            kf.error[0] = '\0';
            kf_go(KF_PASSWORD);
        }
        break;
    case KF_MSG_NOT_NOW:
        if (kf.screen == KF_ASK)
            not_now();
        break;
    case KF_MSG_NEVER: {
        if (kf.screen != KF_ASK || !kf.login)
            break;
        int err = kf.be->choose(DISK_KEEP_NEVER);
        if (err < 0) {
            snprintf(kf.error, sizeof kf.error, "Kovalen can't note that on the stick (%s); "
                     "it asks again at the next start.", error_name(err));
            (void)kf.be->choose(DISK_KEEP_NOT_NOW);
            break;
        }
        say("Keep files: the window closed with \"Don't ask again\"%s", "");
        quit();
        break;
    }
    case KF_MSG_SIZE:
        if (kf.screen == KF_ASK && kf_has_slider() && m->value > 0) {
            uint64_t mib = (uint64_t)m->value;
            set_size(mib > kf.info.free_sectors / KF_MIB ? kf.info.free_sectors : mib * KF_MIB);
        }
        break;
    case KF_MSG_PASSWORD:
        if (kf.screen != KF_PASSWORD)
            break;
        take_password(m);
        if (m->value == KUI_EDIT_SUBMIT)
            start();
        break;
    case KF_MSG_BACK:
        if (kf.screen == KF_PASSWORD)
            escape();
        break;
    case KF_MSG_START:
        if (kf.screen == KF_PASSWORD)
            start();
        break;
    case KF_MSG_WROTE:
        if (kf.screen != KF_KEY)
            break;
        wipe_key();
        kf_go(KF_DONE);
        say("Keep files: the window says it is done%s", "");
        break;
    case KF_MSG_RETRY:
        if (kf.screen != KF_FAILED)
            break;
        kf.error[0] = '\0';
        memset(&kf.status, 0, sizeof kf.status);   /* not the failed try's steps */
        load_info();
        kf_first_screen();
        break;
    case KF_MSG_ASK_AGAIN: {
        if (kf.screen != KF_CANT || !(kf.info.flags & DISK_KEEP_DECLINED))
            break;
        int err = kf.be->choose(DISK_KEEP_ASK_AGAIN);
        if (err < 0) {
            snprintf(kf.error, sizeof kf.error, "Kovalen can't note that on the stick (%s).",
                     error_name(err));
            break;
        }
        kf.error[0] = '\0';
        load_info();
        kf_first_screen();
        break;
    }
    case KF_MSG_FINISHED:
        if (kf.screen == KF_DONE || kf.screen == KF_FAILED || kf.screen == KF_CANT ||
            (kf.screen == KF_WORKING && kf.poll_timer == 0))
            quit();
        break;
    default:
        break;
    }
}

int kf_setup(kui_app *app, void *user)
{
    (void)user;
    kf.kui = app;
    /* A setup that finished after its window was closed: its recovery key
     * waits in the kernel, handed over once. It is read only now that the
     * window is there to show it - read before, a window that can't open
     * would have lost the only copy. */
    if (kf.key[0] == '\0' && kf.screen != KF_WORKING) {
        struct disk_keep_status done;
        if (kf.be->status(&done) == 0) {
            kf_end_status(&done);
            if (done.state == DISK_KEEP_FINISHED && done.recovery_key[0] != '\0') {
                kf.status = done;
                kf_wipe(kf.status.recovery_key, sizeof kf.status.recovery_key);
                strlcpy(kf.key, done.recovery_key, sizeof kf.key);
                kf.key_version++;
                kf.screen = KF_KEY;
                say("Keep files: the window shows the recovery key%s", "");
            }
        }
        kf_wipe(&done, sizeof done);
    }
    kf_go(kf.screen);               /* the keyboard on the first screen's control;
                                     * the working screen's timer */
    return 0;
}

struct kui_app_def kf_app_def(void)
{
    return (struct kui_app_def){
        .size = sizeof(struct kui_app_def), .title = "Keep your files", .icon = "settings",
        .width = KF_WINDOW_W, .height = KF_WINDOW_H, .resizable = false,
        .state = &kf, .state_size = 0, .view = kf_view, .update = kf_update,
        .close_msg = KF_MSG_CLOSE, .keys_msg = KF_MSG_KEYS, .setup = kf_setup,
    };
}

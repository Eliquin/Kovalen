/*
 * page_users.c - Users: who you are, the accounts, passwords.
 *
 * WHAT A PROGRAM CAN SEE
 *   SYS_IDENTITY       the account this program runs as (you)
 *   SYS_ACCOUNT_LIST   the accounts - all of them for root; for anyone
 *                      else only themselves and root ("who else uses
 *                      this computer is none of your business")
 *   SYS_LOGIN (INFO)   how many accounts there are, whether they are kept
 *                      on a disk, whether root still has its built-in
 *                      password
 *   SYS_LOGIN (LOGOUT) end your session: back to the login screen
 *
 *   SYS_LOGIN (PASSWORD) change your own password with the old one
 *                      (TK5c): the kernel checks it, with the waits
 *                      after wrong tries; on a thread of its own, so the
 *                      window stays live while it checks
 *
 * ROOT'S WORK
 * Creating an account needs root. When you are not root, this page asks
 * the system's root dialog (rootwork.c, TK5c): it takes root's password
 * and the new account's password in a window of the system's own, and
 * the kernel runs `settings --create-account NAME` as root - this page
 * never sees either password. Root itself makes and changes accounts
 * with SYS_ACCOUNT (abi/syscall.h; G8d stage 4 - before, a hidden kernel
 * shell typed `passwd` and `users` here); only root sees the other
 * accounts, so only root removes them.
 */
#include "settingsapp.h"
#include "security.h"

enum {
    ID_CHANGE_PASSWORD = 1, ID_ADD, ID_REMOVE, ID_LOGOUT,
    ID_FIELD_CURRENT = 10, ID_FIELD_NEW, ID_FIELD_AGAIN, ID_FIELD_NAME,
    ID_DELETE_HOME, ID_CANCEL, ID_OK,
};

enum sheet { SHEET_NONE, SHEET_PASSWORD, SHEET_ADD, SHEET_REMOVE, SHEET_LOGOUT };

static struct account_entry me;
static bool have_me;
static struct account_entry accounts[ACCOUNT_LIST_MAX];
static int account_count;
static struct login_info login;
static bool have_login;

static struct {
    enum sheet        kind;
    struct look_edit  current, fresh, again, name;  /* on text[] */
    char              text[4][FIELD_MAX];
    bool              delete_home;
    int               target;           /* SHEET_REMOVE: index in accounts */
    char              error[160];
    bool              working;          /* the kernel is on it (own, below) */
} sheet = {
    .current = LOOK_EDIT_ON(sheet.text[0]),
    .fresh = LOOK_EDIT_ON(sheet.text[1]),
    .again = LOOK_EDIT_ON(sheet.text[2]),
    .name = LOOK_EDIT_ON(sheet.text[3]),
};

/* The page's account work, done by the kernel on a thread of its own
 * (the account service takes a moment, a wrong password longer): your own
 * password (SYS_LOGIN's LOGIN_PASSWORD), and root's work - a password
 * set, an account created or deleted (SYS_ACCOUNT, G8d stage 4; before,
 * a hidden kernel shell typed `passwd` and `users` for us). */
enum job_kind { JOB_OWN_PASSWORD, JOB_SET_PASSWORD, JOB_CREATE, JOB_DELETE };
static struct {
    bool          running;
    thread_t      thread;
    enum job_kind kind;
    char          name[ACCOUNT_NAME_MAX];
    char          old[FIELD_MAX], fresh[FIELD_MAX];
    bool          delete_home;
    int64_t       result;
    uint32_t      created_flags;
    struct account_deleted deleted;
    volatile uint32_t done;             /* set by the thread, last         */
} own;

static bool busy(void)
{
    return root_work_busy() || own.running;
}

static bool is_root(void)
{
    return have_me && me.uid == 0;
}

static void reload(void)
{
    have_me = identity(&me) == 0;
    long n = account_list(accounts, ACCOUNT_LIST_MAX);
    /* People and root only: service accounts (100-999, netk ...) can't
     * log in or have a password, so there is nothing to manage. */
    account_count = 0;
    for (long i = 0; i < n && i < ACCOUNT_LIST_MAX; i++)
        if (accounts[i].uid == 0 || accounts[i].uid >= 1000)
            accounts[account_count++] = accounts[i];
    have_login = login_info(&login) == 0;
}

static void enter(void)
{
    reload();
}

/* ------------------------------------------------------------- sheets -- */

static void wipe_fields(void)
{
    field_clear(&sheet.current);
    field_clear(&sheet.fresh);
    field_clear(&sheet.again);
}

static void open_sheet(enum sheet kind, int first_field)
{
    wipe_fields();
    field_clear(&sheet.name);
    field_secret(&sheet.current, true);
    field_secret(&sheet.fresh, true);
    field_secret(&sheet.again, true);
    sheet.kind = kind;
    sheet.error[0] = '\0';
    sheet.working = false;
    sheet.delete_home = false;
    control_focus(first_field, 0);
    app_redraw();
}

static void close_sheet(void)
{
    if (sheet.working)
        return;                         /* let the kernel answer first */
    wipe_fields();
    field_clear(&sheet.name);
    sheet.kind = SHEET_NONE;
    controls.focus_id = -1;
    app_redraw();
}

static bool sheet_open(void)
{
    return sheet.kind != SHEET_NONE;
}

/* The kernel's answer, in words (work(), below). */
static void job_done(bool ok, const char *answer)
{
    sheet.working = false;
    reload();
    if (ok) {
        sheet.kind = SHEET_NONE;
        wipe_fields();
        field_clear(&sheet.name);
        controls.focus_id = -1;
        app_toast(false, "%s", answer);
    } else {
        strlcpy(sheet.error, answer[0] != '\0' ? answer : "Nothing was changed.",
                sizeof sheet.error);
        wipe_fields();
        control_focus(sheet.kind == SHEET_ADD ? ID_FIELD_NEW
                      : is_root() ? ID_FIELD_NEW : ID_FIELD_CURRENT, 0);
    }
    app_redraw();
}

static void wipe_text(char *p, size_t n)
{
    volatile char *v = p;
    for (size_t i = 0; i < n; i++)
        v[i] = 0;
}

static int own_thread(void *unused)
{
    (void)unused;
    switch (own.kind) {
    case JOB_OWN_PASSWORD:
        own.result = login_password(own.old, own.fresh);
        break;
    case JOB_SET_PASSWORD:
        own.result = account_password_set(own.name, own.fresh);
        break;
    case JOB_CREATE:
        own.result = account_make(own.name, own.fresh, &own.created_flags);
        break;
    case JOB_DELETE:
        own.result = account_remove(own.name, own.delete_home ? ACCOUNT_DELETE_HOME : 0,
                                    &own.deleted);
        break;
    }
    wipe_text(own.old, sizeof own.old);
    wipe_text(own.fresh, sizeof own.fresh);
    __atomic_store_n(&own.done, 1, __ATOMIC_RELEASE);
    return 0;
}

static void own_start(enum job_kind kind, const char *name)
{
    own.kind = kind;
    strlcpy(own.name, name != NULL ? name : "", sizeof own.name);
    strlcpy(own.old, kind == JOB_OWN_PASSWORD ? sheet.current.text : "", sizeof own.old);
    strlcpy(own.fresh, kind == JOB_DELETE ? "" : sheet.fresh.text, sizeof own.fresh);
    own.delete_home = sheet.delete_home;
    own.created_flags = 0;
    memset(&own.deleted, 0, sizeof own.deleted);
    own.done = 0;
    int err = thread_create(&own.thread, own_thread, NULL);
    if (err < 0) {
        wipe_text(own.old, sizeof own.old);
        wipe_text(own.fresh, sizeof own.fresh);
        snprintf(sheet.error, sizeof sheet.error, "Nothing could be changed now: %s.",
                 error_name(err));
        return;
    }
    own.running = true;
    sheet.working = true;
    sheet.error[0] = '\0';
}

/* What the kernel answered, in words: false with `text` the reason. */
static bool job_text(char *text, size_t size)
{
    int64_t r = own.result;
    const char *n = own.name;
    switch (own.kind) {
    case JOB_OWN_PASSWORD:
    case JOB_SET_PASSWORD:
        if (r == 0) {
            if (own.kind == JOB_OWN_PASSWORD || strcmp(n, me.name) == 0)
                snprintf(text, size, "Your password was changed.");
            else
                snprintf(text, size, "The password of %s was changed.", n);
            return true;
        }
        if (r == -EACCES && own.kind == JOB_OWN_PASSWORD)
            snprintf(text, size, "That is not your current password; nothing was changed.");
        else if (r == -EAGAIN)
            snprintf(text, size, "Too many wrong passwords: wait a little, then try again.");
        else if (r == -EINVAL)
            snprintf(text, size, own.kind == JOB_OWN_PASSWORD
                     ? "A new password has at least 4 characters, no control characters, "
                       "and is not the built-in one."
                     : "A password is 1-128 characters, with no control characters.");
        else
            snprintf(text, size, "The password could not be changed: %s.",
                     error_name((int)r));
        return false;
    case JOB_CREATE:
        if (r >= 0) {
            snprintf(text, size, "Account '%s' created.%s", n,
                     own.created_flags & ACCOUNT_STATUS_HOME_LATER
                         ? " Its home will be made when it first logs in." : "");
            return true;
        }
        if (r == -EINVAL)
            snprintf(text, size, "'%s' can't be a name, or the password can't be used (no "
                     "control characters).", n);
        else if (r == -EEXIST)
            snprintf(text, size, "There is an account '%s' already.", n);
        else if (r == -ENOSPC)
            snprintf(text, size, "%d accounts is the most there can be.", ACCOUNT_LIST_MAX);
        else
            snprintf(text, size, "'%s' could not be created: %s.", n, error_name((int)r));
        return false;
    case JOB_DELETE:
        if (r == 0 && own.deleted.home_error != 0) {
            snprintf(text, size, "Account '%s' deleted; its home could not be %s: %s.", n,
                     own.delete_home ? "deleted" : "kept", error_name(own.deleted.home_error));
            return true;                /* the account is gone all the same */
        }
        if (r == 0) {
            if (own.delete_home || own.deleted.kept[0] == '\0')
                snprintf(text, size, "Account '%s' deleted.", n);
            else
                snprintf(text, size, "Account '%s' deleted. Its files are root's now, in %s.",
                         n, own.deleted.kept);
            return true;
        }
        if (r == -EBUSY)
            snprintf(text, size, "'%s' is logged in now.", n);
        else
            snprintf(text, size, "'%s' could not be deleted: %s.", n, error_name((int)r));
        return false;
    }
    return false;
}

/* The page's background work: has the kernel answered? */
static uint64_t work(uint64_t now)
{
    if (!own.running)
        return UINT64_MAX;
    if (!__atomic_load_n(&own.done, __ATOMIC_ACQUIRE))
        return now + 50;
    (void)thread_join(own.thread, NULL);
    own.running = false;
    sheet.working = false;
    char text[200];
    bool ok = job_text(text, sizeof text);
    job_done(ok, text);
    return UINT64_MAX;
}

/* The root dialog's answer to Add Account. */
static void add_done(int status)
{
    sheet.working = false;
    reload();
    if (status == 0) {
        app_toast(false, "Account '%s' created.", sheet.name.text);
        sheet.kind = SHEET_NONE;
        wipe_fields();
        field_clear(&sheet.name);
        controls.focus_id = -1;
    } else {
        strlcpy(sheet.error, root_work_text(status), sizeof sheet.error);
        control_focus(ID_FIELD_NAME, 0);
    }
    app_redraw();
}

/* Check what can be checked here, then hand over to the kernel, the root
 * dialog or (root) SYS_ACCOUNT. */
static void submit(void)
{
    if (sheet.working)
        return;
    switch (sheet.kind) {
    case SHEET_PASSWORD:
        if (!is_root() && sheet.current.length == 0) {
            strlcpy(sheet.error, "Type your current password.", sizeof sheet.error);
        } else if (sheet.fresh.length == 0) {
            strlcpy(sheet.error, "Type a new password.", sizeof sheet.error);
        } else if (strcmp(sheet.fresh.text, sheet.again.text) != 0) {
            strlcpy(sheet.error, "The two new passwords are not the same.", sizeof sheet.error);
        } else if (is_root()) {
            own_start(JOB_SET_PASSWORD, me.name);
        } else {
            own_start(JOB_OWN_PASSWORD, NULL);
        }
        break;
    case SHEET_ADD:
        if (!account_name_ok(sheet.name.text)) {
            strlcpy(sheet.error, "A name is 1-31 small letters, digits, _ or -, starting with "
                    "a letter (and not root, admin, user, guest, ...).", sizeof sheet.error);
        } else if (!is_root()) {
            /* The root dialog asks for root's password and the new one. */
            int err = root_work_ask(WM_ROOT_CREATE_ACCOUNT, sheet.name.text, false, add_done);
            if (err < 0)
                strlcpy(sheet.error, root_work_text(err), sizeof sheet.error);
            else {
                sheet.working = true;
                sheet.error[0] = '\0';
            }
        } else if (sheet.fresh.length == 0) {
            strlcpy(sheet.error, "Give the account a password.", sizeof sheet.error);
        } else if (strcmp(sheet.fresh.text, sheet.again.text) != 0) {
            strlcpy(sheet.error, "The two passwords are not the same.", sizeof sheet.error);
        } else {
            own_start(JOB_CREATE, sheet.name.text);
        }
        break;
    case SHEET_REMOVE:
        if (sheet.target >= 0 && sheet.target < account_count)
            own_start(JOB_DELETE, accounts[sheet.target].name);
        break;
    case SHEET_LOGOUT: {
        int err = logout();
        if (err < 0)
            snprintf(sheet.error, sizeof sheet.error, "You could not be logged out: %s.",
                     error_name(err));
        break;
    }
    case SHEET_NONE:
        break;
    }
    app_redraw();
}

/* A labelled field in a sheet; returns the y below it. */
static int32_t sheet_field(struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                           const char *label, int id, struct look_edit *f,
                           const char *placeholder)
{
    gfx_draw_text(s, fonts.normal, x, y, label, COLOR_TEXT_2);
    y += fonts.normal->line_height + 4;
    ui_field(s, gfx_rect_make(x, y, w, 32), id, f, placeholder, !sheet.working);
    return y + 32 + 12;
}

static int32_t sheet_buttons(struct gfx_surface *s, struct gfx_rect box, int32_t y,
                             const char *ok_label, enum button_style style)
{
    if (sheet.error[0] != '\0') {
        int32_t h = gfx_draw_text_wrapped(s, fonts.normal,
                                          gfx_rect_make(box.x + 22, y, box.w - 44, 60),
                                          sheet.error, GFX_ALIGN_LEFT, COLOR_DANGER);
        y += h + 10;
    }
    const char *label = sheet.working ? "Working..." : ok_label;
    int32_t ok_w = button_width(label) + 8, cancel_w = button_width("Cancel") + 8;
    int32_t right = box.x + box.w - 22;
    ui_button(s, gfx_rect_make(right - ok_w, y, ok_w, 32), ID_OK, 0, label, style,
              !sheet.working);
    ui_button(s, gfx_rect_make(right - ok_w - 10 - cancel_w, y, cancel_w, 32), ID_CANCEL, 0,
              "Cancel", BUTTON_NORMAL, !sheet.working);
    if (sheet.working) {
        /* The kernel is on it (a wrong password takes it ~2 s). */
        draw_spinner(s, (float)(right - ok_w - 10 - cancel_w - 22), (float)y + 16.0f, 9.0f);
        app_animate();
    }
    return y + 32 + 20;
}

static void draw_sheet(struct gfx_surface *s, struct gfx_rect panel)
{
    /* Drawn twice: once to measure the height (into an empty clip), then
     * for real in a box that fits. */
    for (int pass = 0; pass < 2; pass++) {
        static int32_t height = 300;
        int count_before = controls.count;
        struct gfx_rect saved = s->clip;
        if (pass == 0)
            s->clip = gfx_rect_make(0, 0, 0, 0);
        struct gfx_rect box;
        if (pass == 0) {
            box = gfx_rect_make(panel.x + (panel.w - 420) / 2, panel.y, 420, height);
            if (box.w > panel.w - 24)
                box.w = panel.w - 24;
        } else {
            box = draw_sheet_box(s, panel, 420, height,
                                 sheet.kind == SHEET_PASSWORD ? "Change Password"
                                 : sheet.kind == SHEET_ADD    ? "Add Account"
                                 : sheet.kind == SHEET_REMOVE ? "Remove Account"
                                                              : "Log Out");
        }
        int32_t x = box.x + 22, w = box.w - 44;
        int32_t y = box.y + 54;
        char text[200];
        switch (sheet.kind) {
        case SHEET_PASSWORD:
            if (!is_root())
                y = sheet_field(s, x, y, w, "Current password", ID_FIELD_CURRENT,
                                &sheet.current, NULL);
            y = sheet_field(s, x, y, w, "New password", ID_FIELD_NEW, &sheet.fresh, NULL);
            y = sheet_field(s, x, y, w, "The same again", ID_FIELD_AGAIN, &sheet.again, NULL);
            y = sheet_buttons(s, box, y + 4, "Change Password", BUTTON_PRIMARY);
            break;
        case SHEET_ADD:
            y = sheet_field(s, x, y, w, "Name", ID_FIELD_NAME, &sheet.name, "e.g. alice");
            if (is_root()) {
                y = sheet_field(s, x, y, w, "Password", ID_FIELD_NEW, &sheet.fresh, NULL);
                y = sheet_field(s, x, y, w, "The same again", ID_FIELD_AGAIN, &sheet.again,
                                NULL);
            } else {
                y = draw_note(s, x - 2, y - 4, w + 4, "Only the administrator adds accounts: "
                              "Kovalen asks for root's password, and the new account's, in "
                              "a window of its own.") + 12;
            }
            y = draw_note(s, x - 2, y - 4, w + 4, "The account gets a home folder, /home/NAME, "
                          "that only it (and root) can see.") + 12;
            y = sheet_buttons(s, box, y, "Create Account", BUTTON_PRIMARY);
            break;
        case SHEET_REMOVE: {
            const char *name = sheet.target >= 0 && sheet.target < account_count
                             ? accounts[sheet.target].name : "?";
            snprintf(text, sizeof text, "Remove the account \"%s\"? It can't log in any more.",
                     name);
            y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x, y, w, 60), text,
                                       GFX_ALIGN_LEFT, COLOR_TEXT) + 14;
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x, y, w - 60, 24),
                             "Also delete their files", GFX_ALIGN_LEFT, COLOR_TEXT);
            ui_switch(s, x + w, y + 12, ID_DELETE_HOME, sheet.delete_home, !sheet.working);
            y += 30;
            snprintf(text, sizeof text, sheet.delete_home
                     ? "/home/%s and everything in it is deleted."
                     : "Their files are kept for root, as /home/%s.old.", name);
            y = draw_note(s, x - 2, y, w + 4, text) + 16;
            y = sheet_buttons(s, box, y, "Remove", BUTTON_DANGER);
            break;
        }
        case SHEET_LOGOUT:
            snprintf(text, sizeof text, "Log out %s? Every program you started ends; the "
                     "login screen comes back.", have_me ? me.name : "");
            y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x, y, w, 60), text,
                                       GFX_ALIGN_LEFT, COLOR_TEXT) + 18;
            y = sheet_buttons(s, box, y, "Log Out", BUTTON_PRIMARY);
            break;
        case SHEET_NONE:
            break;
        }
        s->clip = saved;
        if (pass == 0) {
            height = y - box.y;
            controls.count = count_before;  /* the measuring pass adds none */
        }
    }
}

static bool key(const struct input_event *e)
{
    if (!sheet_open() || e->action == KEY_ACTION_RELEASE)
        return false;
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        /* Enter in a field: on to the next field, or submit after the
         * last one; on a button the main loop presses it. */
        int id = controls.focus_id;
        if (id >= ID_FIELD_CURRENT && id <= ID_FIELD_NAME) {
            bool next = false;
            for (int i = 0; i < controls.count; i++) {
                if (next && controls.list[i].kind == CONTROL_FIELD) {
                    control_focus(controls.list[i].id, 0);
                    return true;
                }
                if (controls.list[i].id == id)
                    next = true;
            }
            submit();
            return true;
        }
        return false;
    }
    struct look_edit *f = NULL;
    switch (controls.focus_id) {
    case ID_FIELD_CURRENT: f = &sheet.current; break;
    case ID_FIELD_NEW:     f = &sheet.fresh;   break;
    case ID_FIELD_AGAIN:   f = &sheet.again;   break;
    case ID_FIELD_NAME:    f = &sheet.name;    break;
    default:               return false;
    }
    if (sheet.working)
        return true;
    return field_key(f, e);
}

/* --------------------------------------------------------------- page -- */

static const char *kind_of(const struct account_entry *a)
{
    return a->uid == 0 ? "Administrator" : "Standard account";
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    char text[160];

    /* You. */
    struct gfx_rect card = gfx_rect_make(x, y, w, 96);
    draw_card(s, card);
    anchor_add("Your account", card);
    const char *name = have_me ? me.name : "unknown";
    draw_avatar(s, (float)(x + 50), (float)(y + 48), 28.0f, name, false);
    gfx_draw_text_fit(s, fonts.medium, x + 92, y + 22, name, w - 110, COLOR_TEXT);
    snprintf(text, sizeof text, "%s \xC2\xB7 home folder /home/%s",
             have_me ? kind_of(&me) : "", name);
    gfx_draw_text_fit(s, fonts.normal, x + 92, y + 22 + fonts.medium->line_height + 2, text,
                      w - 110, COLOR_TEXT_2);
    snprintf(text, sizeof text, "Logged in \xC2\xB7 user id %u, group %s", have_me ? me.uid : 0,
             have_me ? me.group : "?");
    gfx_draw_text_fit(s, fonts.small, x + 92, y + 22 + fonts.medium->line_height + 20, text,
                      w - 110, COLOR_TEXT_3);
    y += card.h + 12;

    /* What you can do about yourself. */
    int32_t bw = button_width("Change Password...");
    ui_button(s, gfx_rect_make(x, y, bw, 32), ID_CHANGE_PASSWORD, 0, "Change Password...",
              BUTTON_NORMAL, have_me && !busy());
    anchor_add("Change Password", gfx_rect_make(x, y, bw, 32));
    int32_t lw = button_width("Log Out...");
    ui_button(s, gfx_rect_make(x + bw + 10, y, lw, 32), ID_LOGOUT, 0, "Log Out...",
              BUTTON_NORMAL, have_me);
    anchor_add("Log Out", gfx_rect_make(x + bw + 10, y, lw, 32));
    y += 32 + 24;

    if (have_login && (login.flags & (LOGIN_FLAG_DEFAULT_ROOT | LOGIN_FLAG_RECOVERY_KEY))) {
        struct gfx_rect warn = gfx_rect_make(x, y, w, 0);
        const char *msg = (login.flags & LOGIN_FLAG_DEFAULT_ROOT)
            ? (is_root()
               ? "root still has its built-in password (\"toor\"). Anyone who reads the "
                 "Kovalen guide knows it: change it with Change Password."
               : "root still has its built-in password (\"toor\"); whoever looks after this "
                 "computer should change it.")
            : (is_root()
               ? "root's password is still the recovery key of the encrypted homes (a login "
                 "used it). Choose a new one now with Change Password."
               : "root's password is still the recovery key of the encrypted homes; whoever "
                 "looks after this computer should change it.");
        int32_t h = gfx_text_wrapped_height(fonts.normal, msg, w - 50) + 22;
        warn.h = h;
        gfx_fill_round_rect(s, warn, 8, gfx_rgba(0xF0, 0xB4, 0x3C, 0x26));
        gfx_draw_round_rect(s, warn, 8, 1, gfx_rgba(0xF0, 0xB4, 0x3C, 0x80));
        gfx_fill_circle(s, (float)(x + 20), (float)(y + 20), 8.0f, COLOR_WARNING);
        gfx_draw_text_in(s, fonts.bold, gfx_rect_make(x + 12, y + 12, 16, 16), "!",
                         GFX_ALIGN_CENTER, gfx_rgb(0x30, 0x20, 0x00));
        gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x + 38, y + 11, w - 50, h), msg,
                              GFX_ALIGN_LEFT, COLOR_TEXT);
        y += h + 20;
    }

    /* The accounts. */
    y = draw_heading(s, x, y, w, "Accounts on this computer");
    int rows = account_count > 0 ? account_count : 1;
    card = gfx_rect_make(x, y, w, rows * 52);
    draw_card(s, card);
    for (int i = 0; i < account_count; i++) {
        const struct account_entry *a = &accounts[i];
        int32_t ry = y + i * 52;
        if (i > 0)
            draw_separator(s, x + 60, ry, w - 74);
        bool you = have_me && a->uid == me.uid;
        draw_avatar(s, (float)(x + 32), (float)(ry + 26), 16.0f, a->name, you);
        snprintf(text, sizeof text, "%s%s", a->name, you ? "  (you)" : "");
        char detail[160];
        snprintf(detail, sizeof detail, "%s \xC2\xB7 uid %u%s%s", kind_of(a), a->uid,
                 a->description[0] != '\0' ? " \xC2\xB7 " : "", a->description);
        bool removable = is_root() && !you && a->uid != 0;
        int32_t rw = removable ? button_width("Remove...") + 20 : 0;
        draw_row(s, gfx_rect_make(x + 46, ry, w - 46 - rw, 52), text, detail, NULL);
        if (removable)
            ui_button(s, gfx_rect_make(x + w - rw + 4, ry + 11, rw - 18, 30), ID_REMOVE, i,
                      "Remove...", BUTTON_NORMAL, !busy());
    }
    if (account_count == 0)
        draw_row(s, gfx_rect_make(x, y, w, 52), "The accounts could not be read", NULL, NULL);
    y += card.h + 12;

    int32_t aw = button_width("Add Account...");
    ui_button(s, gfx_rect_make(x, y, aw, 32), ID_ADD, 0, "Add Account...", BUTTON_NORMAL,
              !busy());
    anchor_add("Add Account", gfx_rect_make(x, y, aw, 32));
    y += 32 + 12;

    text[0] = '\0';
    if (have_login && !is_root() && login.accounts > (uint32_t)account_count)
        snprintf(text, sizeof text, "There are %u accounts; only root sees all of them. ",
                 login.accounts);
    size_t used = strlen(text);
    snprintf(text + used, sizeof text - used, "%s",
             have_login && (login.flags & LOGIN_FLAG_IN_MEMORY)
                 ? "There is no system disk: accounts and homes are kept in memory, and "
                   "forgotten at shutdown."
                 : "Accounts and homes are kept on the system disk.");
    y = draw_note(s, x, y, w, text);
    y = draw_note(s, x, y + 6, w,
                  "In the Terminal: 'passwd' changes your password, 'users' lists, creates "
                  "and deletes accounts (as root, or with sudo).");
    return y - area.y;
}

static void activate(int id, int value)
{
    switch (id) {
    case ID_CHANGE_PASSWORD:
        open_sheet(SHEET_PASSWORD, is_root() ? ID_FIELD_NEW : ID_FIELD_CURRENT);
        break;
    case ID_ADD:
        open_sheet(SHEET_ADD, ID_FIELD_NAME);
        break;
    case ID_REMOVE:
        open_sheet(SHEET_REMOVE, ID_CANCEL);
        sheet.target = value;
        break;
    case ID_LOGOUT:
        open_sheet(SHEET_LOGOUT, ID_CANCEL);
        break;
    case ID_DELETE_HOME:
        sheet.delete_home = !sheet.delete_home;
        break;
    case ID_CANCEL:
        close_sheet();
        break;
    case ID_OK:
        submit();
        break;
    default:
        break;                          /* a field: the click focused it */
    }
    app_redraw();
}

/* ----------------------------------------------- without a window (TK5c) -- */

/* What the root dialog runs as root (abi/syscall.h LOGIN_ROOT_RUN; the
 * kernel's list): the same account work as this page, without a window,
 * by SYS_ACCOUNT (G8d stage 4). The new password comes on standard
 * input, one line (the dialog writes it to a pipe and closes it): never
 * on a command line. */
/* One line of standard input, without its '\n'. False: nothing, too
 * long, or it can't be read. */
/* One line from standard input into out: its length, 0 for none, or
 * -E2BIG when it doesn't fit (refused, never cut short). */
static long read_secret_line(char *out, size_t size)
{
    size_t n = 0;
    for (;;) {
        char c;
        long got = file_read(STD_INPUT, &c, 1);
        if (got <= 0 || c == '\n')
            break;
        if (n + 1 >= size) {
            volatile char *v = out;
            for (size_t i = 0; i < size; i++)
                v[i] = 0;
            return -E2BIG;
        }
        out[n++] = c;
    }
    out[n] = '\0';
    return (long)n;
}

int users_account_cli(int argc, char **argv)
{
    bool create = strcmp(argv[1], "--create-account") == 0;
    bool home = argc == 4 && !create && strcmp(argv[3], "--delete-home") == 0;
    if (argc < 3 || argc > 4 || (argc == 4 && !home) || !account_name_ok(argv[2])) {
        printf("usage: settings --create-account NAME   (the password on standard input)\n"
               "       settings --delete-account NAME [--delete-home]\n");
        return 2;
    }
    have_me = identity(&me) == 0;
    if (!is_root()) {
        printf("settings: only root changes accounts here; Settings > Users asks for root's "
               "password\n");
        return 3;
    }
    char secret[FIELD_MAX];
    secret[0] = '\0';
    if (!create) {
        struct account_deleted done;
        int err = account_remove(argv[2], home ? ACCOUNT_DELETE_HOME : 0, &done);
        if (err == -EBUSY)
            printf("'%s' is logged in now; nothing was changed.\n", argv[2]);
        else if (err < 0)
            printf("'%s' could not be deleted: %s.\n", argv[2], error_name(err));
        else if (done.home_error != 0)
            printf("Account '%s' deleted; its home could not be %s: %s.\n", argv[2],
                   home ? "deleted" : "kept", error_name(done.home_error));
        else if (!home && done.kept[0] != '\0')
            printf("Account '%s' deleted. Its files are root's now, in %s.\n", argv[2],
                   done.kept);
        else
            printf("Account '%s' deleted.\n", argv[2]);
        return err < 0 ? 1 : 0;
    }
    long got = read_secret_line(secret, sizeof secret);
    if (got <= 0) {
        printf(got == -E2BIG ? "The password for '%s' is too long (at most %d "
                               "characters); nothing was changed.\n"
                             : "No password was given for '%s'; nothing was changed.\n",
               argv[2], FIELD_MAX - 1);
        return 1;
    }
    uint32_t flags = 0;
    int64_t uid = account_make(argv[2], secret, &flags);
    volatile char *v = secret;
    for (size_t i = 0; i < sizeof secret; i++)
        v[i] = 0;
    if (uid == -EEXIST)
        printf("There is an account '%s' already; nothing was changed.\n", argv[2]);
    else if (uid == -EINVAL)
        printf("'%s' can't be a name, or the password can't be used; nothing was changed.\n",
               argv[2]);
    else if (uid == -ENOSPC)
        printf("%d accounts is the most there can be; nothing was changed.\n",
               ACCOUNT_LIST_MAX);
    else if (uid < 0)
        printf("'%s' could not be created: %s.\n", argv[2], error_name((int)uid));
    else
        printf("Account '%s' created (uid %lld).%s\n", argv[2], (long long)uid,
               flags & ACCOUNT_STATUS_HOME_LATER ? " Its home will be made at its first login."
                                                 : "");
    return uid < 0 ? 1 : 0;
}

const struct page page_users = {
    .name = "Users",
    .key = "users",
    .keywords = "Accounts=Accounts on this computer|Change password=Change Password|"
                "Password=Change Password|Add account=Add Account|New user=Add Account|"
                "Remove account=Accounts on this computer|Log out=Log Out|"
                "Administrator=Accounts on this computer|root=Accounts on this computer|"
                "Home folder=Your account",
    .icon = ICON_USERS,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .key_press = key,
    .work = work,
    .sheet_open = sheet_open,
    .draw_sheet = draw_sheet,
    .close_sheet = close_sheet,
};

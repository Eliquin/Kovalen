/*
 * page_users.c - Accounts: who you are, the accounts, passwords.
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
 * the system's root dialog (rootwork.c, TK5c): it takes the new account's
 * password in a window of the system's own (K1401), root's password is
 * typed on the kernel's secure screen (K1400), and
 * the kernel runs `settings --create-account NAME` as root - this page
 * never sees either password. Root itself makes and changes accounts
 * with SYS_ACCOUNT (abi/syscall.h; G8d stage 4 - before, a hidden kernel
 * shell typed `passwd` and `users` here); only root sees the other
 * accounts, so only root removes them.
 */
#include "settingsapp.h"
#include "security.h"
#include "lib/password_rule.h"     /* PASSWORD_RULE_TEXT (K1435) */

enum {
    ID_CHANGE_PASSWORD = 1, ID_ADD, ID_REMOVE, ID_LOGOUT, ID_LOCK,
    ID_FIELD_CURRENT = 10, ID_FIELD_NEW, ID_FIELD_AGAIN, ID_FIELD_NAME,
    ID_DELETE_HOME, ID_CANCEL, ID_OK,
};

/* A password's room: the kernel takes up to 128 characters (and refuses,
 * never cuts, a longer one: so does this page). */
#define PASSWORD_TEXT 129

enum sheet { SHEET_NONE, SHEET_PASSWORD, SHEET_ADD, SHEET_REMOVE, SHEET_LOGOUT };

static struct account_entry me;
static bool have_me;
static struct account_entry accounts[ACCOUNT_LIST_MAX];
static int account_count;
static struct login_info login;
static bool have_login;

/* The dialog. The three passwords are kui's system password boxes
 * (KUI_PASSWORD: dots and a hold-to-show eye, never in the meaning tree,
 * agents can't type in them); the page's copies below are wiped when the
 * dialog closes, after each try and when the page is left. */
static struct {
    enum sheet kind;
    char       current[PASSWORD_TEXT], fresh[PASSWORD_TEXT], again[PASSWORD_TEXT];
    char       name[ACCOUNT_NAME_MAX];
    bool       delete_home;
    int        target;                  /* SHEET_REMOVE: index in accounts */
    char       error[160];
    bool       working;                 /* the kernel is on it (own, below) */
} sheet;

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
    char          old[PASSWORD_TEXT], fresh[PASSWORD_TEXT];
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

/* ------------------------------------------------------------- dialog -- */

static void wipe_text(char *p, size_t n)
{
    volatile char *v = p;
    for (size_t i = 0; i < n; i++)
        v[i] = 0;
}

static void wipe_fields(void)
{
    wipe_text(sheet.current, sizeof sheet.current);
    wipe_text(sheet.fresh, sizeof sheet.fresh);
    wipe_text(sheet.again, sizeof sheet.again);
}

static void open_sheet(enum sheet kind)
{
    wipe_fields();
    sheet.name[0] = '\0';
    sheet.kind = kind;
    sheet.error[0] = '\0';
    sheet.working = false;
    sheet.delete_home = false;
}

static void close_sheet(void)
{
    if (sheet.working)
        return;                         /* let the kernel answer first */
    wipe_fields();
    sheet.name[0] = '\0';
    sheet.kind = SHEET_NONE;
}

/* The kernel's answer, in words (work(), below). */
static void job_done(bool ok, const char *answer)
{
    sheet.working = false;
    reload();
    wipe_fields();                      /* typed again after a wrong one */
    if (ok) {
        sheet.kind = SHEET_NONE;
        sheet.name[0] = '\0';
        app_toast(false, "%s", answer);
    } else {
        strlcpy(sheet.error, answer[0] != '\0' ? answer : "Nothing was changed.",
                sizeof sheet.error);
    }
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
    strlcpy(own.old, kind == JOB_OWN_PASSWORD ? sheet.current : "", sizeof own.old);
    strlcpy(own.fresh, kind == JOB_DELETE ? "" : sheet.fresh, sizeof own.fresh);
    wipe_fields();                      /* the thread's copies are the only ones */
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
            /* K1435: every new password, own or set by root, meets the
             * rule (lib/password_rule.h). */
            snprintf(text, size, "Not that one - %s; no control characters, at most 128 "
                     "bytes, and not the built-in one.", PASSWORD_RULE_TEXT);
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
        else if (r == -EROFS)
            snprintf(text, size, "'%s' was not deleted: the homes are released (attach them "
                     "or log in again first).", n);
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
        app_toast(false, "Account '%s' created.", sheet.name);
        sheet.kind = SHEET_NONE;
        wipe_fields();
        sheet.name[0] = '\0';
    } else {
        strlcpy(sheet.error, root_work_text(status), sizeof sheet.error);
    }
}

/* Check what can be checked here, then hand over to the kernel, the root
 * dialog or (root) SYS_ACCOUNT. */
static void submit(void)
{
    if (sheet.working)
        return;
    switch (sheet.kind) {
    case SHEET_PASSWORD:
        if (!is_root() && sheet.current[0] == '\0') {
            strlcpy(sheet.error, "Type your current password.", sizeof sheet.error);
        } else if (sheet.fresh[0] == '\0') {
            strlcpy(sheet.error, "Type a new password.", sizeof sheet.error);
        } else if (strcmp(sheet.fresh, sheet.again) != 0) {
            strlcpy(sheet.error, "The two new passwords are not the same.", sizeof sheet.error);
        } else if (is_root()) {
            own_start(JOB_SET_PASSWORD, me.name);
        } else {
            own_start(JOB_OWN_PASSWORD, NULL);
        }
        break;
    case SHEET_ADD:
        if (!account_name_ok(sheet.name)) {
            strlcpy(sheet.error, "A name is 1-31 small letters, digits, _ or -, starting with "
                    "a letter (and not root, admin, user, guest, ...).", sizeof sheet.error);
        } else if (!is_root()) {
            /* The root dialog asks for root's password and the new one. */
            int err = root_work_ask(WM_ROOT_CREATE_ACCOUNT, sheet.name, false, add_done);
            if (err < 0)
                strlcpy(sheet.error, root_work_text(err), sizeof sheet.error);
            else {
                sheet.working = true;
                sheet.error[0] = '\0';
            }
        } else if (sheet.fresh[0] == '\0') {
            strlcpy(sheet.error, "Give the account a password.", sizeof sheet.error);
        } else if (strcmp(sheet.fresh, sheet.again) != 0) {
            strlcpy(sheet.error, "The two passwords are not the same.", sizeof sheet.error);
        } else {
            own_start(JOB_CREATE, sheet.name);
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
    if (sheet.kind == SHEET_PASSWORD || sheet.kind == SHEET_ADD)
        wipe_fields();                  /* a refusal: typed again; a start: copied */
}

static void label(kui_ui *ui, const char *key, const char *text)
{
    kui_text(ui, text, .key = kui_key(key), .color = KUI_TOKEN(KUI_C_TEXT_2));
}

/* A labelled password box; the box is keyed by its message id. */
static void password(kui_ui *ui, const char *key, const char *name, char *text, int id)
{
    label(ui, key, name);
    kui_password(ui, text, KUI_KEY_N("password", (uint64_t)id), .name = name, .msg = PM(id),
                 .max_length = PASSWORD_TEXT - 1, .width = KUI_GROW,
                 .flags = sheet.working ? KUI_DISABLED : 0);
}

static void caption(kui_ui *ui, const char *key, const char *text)
{
    kui_text(ui, text, .key = kui_key(key), .flags = KUI_WRAP, .width = KUI_GROW,
             .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
}

static void view_sheet(kui_ui *ui)
{
    if (sheet.kind == SHEET_NONE)
        return;
    static const char *const titles[] = { "", "Change Password", "Add Account",
                                          "Remove Account", "Log Out" };
    static const char *const oks[] = { "", "Change Password", "Create Account", "Remove",
                                       "Log Out" };
    kui_dialog_open(ui, KUI_P(.flags = PAGE_DIALOG_FLAGS, .key = kui_key("sheet"), .msg = PM(ID_CANCEL),
                              .width = KUI_FIXED(420), .gap = 8), titles[sheet.kind]);
    char text[200];
    switch (sheet.kind) {
    case SHEET_PASSWORD:
        if (!is_root())
            password(ui, "current", "Current password", sheet.current, ID_FIELD_CURRENT);
        password(ui, "new", "New password", sheet.fresh, ID_FIELD_NEW);
        password(ui, "again", "The same again", sheet.again, ID_FIELD_AGAIN);
        caption(ui, "note", "At least 8 characters, not a common one like \"password\". "
                            "Hold the eye to see what you typed.");
        break;
    case SHEET_ADD:
        label(ui, "name-label", "Name");
        kui_field(ui, sheet.name, .key = kui_key("name"), .name = "Name",
                  .placeholder = "e.g. alice", .msg = PM(ID_FIELD_NAME),
                  .max_length = ACCOUNT_NAME_MAX - 1, .width = KUI_GROW,
                  .flags = sheet.working ? KUI_DISABLED : 0);
        if (is_root()) {
            password(ui, "new", "Password", sheet.fresh, ID_FIELD_NEW);
            password(ui, "again", "The same again", sheet.again, ID_FIELD_AGAIN);
        } else {
            caption(ui, "root-note", "Only the administrator adds accounts: Kovalen asks for "
                                     "root's password, and the new account's, in a window of "
                                     "its own.");
        }
        caption(ui, "home-note", "The account gets a home folder, /home/NAME, that only it "
                                 "(and root) can see.");
        break;
    case SHEET_REMOVE: {
        const char *name = sheet.target >= 0 && sheet.target < account_count
                         ? accounts[sheet.target].name : "?";
        snprintf(text, sizeof text, "Remove the account \"%s\"? It can't log in any more.",
                 name);
        kui_text(ui, text, .key = kui_key("question"), .flags = KUI_WRAP, .width = KUI_GROW);
        kui_row(ui, .key = kui_key("home"), .width = KUI_GROW, .align_y = KUI_CENTER) {
            kui_text(ui, "Also delete their files", .width = KUI_GROW);
            kui_switch(ui, "", .key = kui_key("switch"), .name = "Also delete their files",
                       .checked = sheet.delete_home, .msg = PM(ID_DELETE_HOME),
                       .flags = sheet.working ? KUI_DISABLED : 0);
        }
        snprintf(text, sizeof text, sheet.delete_home
                 ? "/home/%s and everything in it is deleted."
                 : "Their files are kept for root, as /home/%s.old.", name);
        caption(ui, "home-note", text);
        break;
    }
    case SHEET_LOGOUT:
        snprintf(text, sizeof text, "Log out %s? Every program you started ends; the login "
                 "screen comes back.", have_me ? me.name : "");
        kui_text(ui, text, .key = kui_key("question"), .flags = KUI_WRAP, .width = KUI_GROW);
        break;
    case SHEET_NONE:
        break;
    }
    if (sheet.error[0] != '\0')
        part_status(ui, sheet.error, DOT_DANGER);
    kui_row(ui, .key = kui_key("buttons"), .width = KUI_GROW, .gap = 8, .align_x = KUI_END,
            .align_y = KUI_CENTER) {
        if (sheet.working)
            kui_spinner(ui, .key = kui_key("busy"), .name = "Working");
        kui_button(ui, "Cancel", .key = kui_key("cancel"), .msg = PM(ID_CANCEL),
                   .flags = sheet.working ? KUI_DISABLED : 0);
        kui_button(ui, sheet.working ? "Working..." : oks[sheet.kind], .key = kui_key("ok"),
                   .msg = PM(ID_OK),
                   .variant = sheet.kind == SHEET_REMOVE ? KUI_BUTTON_DANGER
                                                         : KUI_BUTTON_PRIMARY,
                   .flags = sheet.working ? KUI_DISABLED : 0);
    }
    kui_close(ui);
}

/* --------------------------------------------------------------- page -- */

static const char *kind_of(const struct account_entry *a)
{
    return a->uid == 0 ? "Administrator" : "Standard account";
}

/* An account's round picture: its initial on a colour of its name
 * (draw_avatar; user = the account, a flag in the low bit: you). */
static void paint_avatar(void *user, struct gfx_surface *s, struct gfx_rect r,
                         const struct kui_theme *theme, uint32_t scale)
{
    (void)theme;
    (void)scale;
    uintptr_t v = (uintptr_t)user;
    const struct account_entry *a = (const struct account_entry *)(v & ~(uintptr_t)1);
    float radius = (float)(r.w < r.h ? r.w : r.h) / 2.0f;
    draw_avatar(s, (float)r.x + (float)r.w / 2.0f, (float)r.y + (float)r.h / 2.0f, radius,
                a->name, (v & 1) != 0);
}

static struct kui_painter avatars[ACCOUNT_LIST_MAX + 1];

static uint32_t name_hash(const char *name)
{
    uint32_t hash = 2166136261u;
    for (const char *p = name; *p != '\0'; p++)
        hash = (hash ^ (uint8_t)*p) * 16777619u;
    return hash;
}

static void avatar(kui_ui *ui, int slot, const struct account_entry *a, bool you,
                   int32_t points)
{
    struct kui_painter *p = &avatars[slot];
    p->paint = paint_avatar;
    p->user = (void *)((uintptr_t)a | (you ? 1u : 0u));
    p->version = (name_hash(a->name) << 1) | (you ? 1u : 0u) | 0x80000000u;
    kui_custom(ui, .key = kui_key("avatar"), .painter = p, .width = KUI_FIXED(points),
               .height = KUI_FIXED(points), .name = a->name);
}

static void view(kui_ui *ui)
{
    char text[200];
    /* You. */
    static struct account_entry unknown = { .name = "unknown" };
    const struct account_entry *self = have_me ? &me : &unknown;
    kui_row(ui, .key = part_anchor_key("Your account"), .width = KUI_GROW, .gap = 18,
            .align_y = KUI_CENTER, .background = KUI_TOKEN(KUI_C_CARD),
            .border = KUI_TOKEN(KUI_C_CARD_BORDER), .radius = 8,
            .pad = { .left = 22, .right = 16, .top = 18, .bottom = 18 },
            .name = "Your account") {
        avatar(ui, ACCOUNT_LIST_MAX, self, false, 56);
        kui_column(ui, .width = KUI_GROW, .gap = 3) {
            kui_text(ui, self->name, .font = KUI_FONT(KUI_F_TITLE));
            snprintf(text, sizeof text, "%s, home folder /home/%s",
                     have_me ? kind_of(&me) : "", self->name);
            kui_text(ui, text, .color = KUI_TOKEN(KUI_C_TEXT_2), .flags = KUI_WRAP,
                     .width = KUI_GROW);
            snprintf(text, sizeof text, "Logged in, user id %u, group %s",
                     have_me ? me.uid : 0, have_me ? me.group : "?");
            kui_text(ui, text, .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
    }
    part_card_open(ui, "you");
    part_action(ui, "Change Password", is_root() ? "root's password"
                                                 : "Your own; the current one is asked first",
                "Change...", ID_CHANGE_PASSWORD, 0, PART_NORMAL, have_me && !busy());
    part_line(ui);
    part_action(ui, "Sign-in & Lock", "Locking the screen, when it locks by itself", "Open",
                ID_LOCK, 0, PART_NORMAL, true);
    part_line(ui);
    part_action(ui, "Log Out", "End every program you started; back to the login screen",
                "Log Out...", ID_LOGOUT, 0, PART_NORMAL, have_me);
    part_close(ui);

    if (have_login && (login.flags & (LOGIN_FLAG_DEFAULT_ROOT | LOGIN_FLAG_RECOVERY_KEY))) {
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
        part_status(ui, msg, DOT_WARNING);
    }

    /* The accounts. */
    part_heading(ui, "Accounts on this computer");
    part_card_open(ui, "accounts");
    for (int i = 0; i < account_count; i++) {
        const struct account_entry *a = &accounts[i];
        if (i > 0)
            part_line(ui);
        bool you = have_me && a->uid == me.uid;
        char title[ACCOUNT_NAME_MAX + 8], detail[160];
        snprintf(title, sizeof title, "%s%s", a->name, you ? " (you)" : "");
        snprintf(detail, sizeof detail, "%s, uid %u%s%s", kind_of(a), a->uid,
                 a->description[0] != '\0' ? ", " : "", a->description);
        bool removable = is_root() && !you && a->uid != 0;
        /* keyed by the uid: a removed account takes only its row */
        kui_row(ui, KUI_KEY_N("account", a->uid), .width = KUI_GROW, .gap = 12,
                .min_height = 52, .align_y = KUI_CENTER,
                .pad = { .left = 14, .right = 14, .top = 6, .bottom = 6 }, .name = a->name) {
            avatar(ui, i, a, you, 32);
            kui_column(ui, .width = KUI_GROW, .gap = 2) {
                kui_text(ui, title, .flags = KUI_WRAP, .width = KUI_GROW);
                kui_text(ui, detail, .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(KUI_C_TEXT_3), .flags = KUI_WRAP,
                         .width = KUI_GROW);
            }
            if (removable)
                kui_button(ui, "Remove...", .key = kui_key("ctl"), .msg = PMC(ID_REMOVE, i),
                           .flags = busy() ? KUI_DISABLED : 0);
        }
    }
    if (account_count == 0)
        part_value(ui, "The accounts could not be read", NULL, NULL);
    part_line(ui);
    part_action(ui, "Add Account", is_root() ? "A new person on this computer"
                                             : "The system asks for root's password",
                "Add...", ID_ADD, 0, PART_NORMAL, !busy());
    part_close(ui);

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
    part_note(ui, text);
    part_note(ui, "In the Terminal: 'passwd' changes your password, 'users' lists, creates "
                  "and deletes accounts (as root, or with sudo).");
    view_sheet(ui);
}

static void update(int id, int value, const struct kui_msg *m)
{
    switch (id) {
    case ID_CHANGE_PASSWORD:
        open_sheet(SHEET_PASSWORD);
        break;
    case ID_ADD:
        open_sheet(SHEET_ADD);
        break;
    case ID_REMOVE:
        if (value >= 0 && value < account_count) {
            open_sheet(SHEET_REMOVE);
            sheet.target = value;
        }
        break;
    case ID_LOGOUT:
        open_sheet(SHEET_LOGOUT);
        break;
    case ID_LOCK:
        app_show_page("accounts/lock");
        break;
    case ID_DELETE_HOME:
        if (!sheet.working)
            sheet.delete_home = m->value != 0;
        break;
    case ID_FIELD_CURRENT:
    case ID_FIELD_NEW:
    case ID_FIELD_AGAIN:
    case ID_FIELD_NAME: {
        if (sheet.working)
            break;
        char *to = id == ID_FIELD_CURRENT ? sheet.current
                 : id == ID_FIELD_NEW     ? sheet.fresh
                 : id == ID_FIELD_AGAIN   ? sheet.again : sheet.name;
        size_t size = id == ID_FIELD_NAME ? sizeof sheet.name : PASSWORD_TEXT;
        if (!part_text(m, to, size)) {
            wipe_text(to, size);        /* never a password cut short */
            strlcpy(sheet.error, "That is too long.", sizeof sheet.error);
            break;
        }
        sheet.error[0] = '\0';
        /* Enter in the last box submits (kui moves on with Tab). */
        if (m->value == KUI_EDIT_SUBMIT)
            submit();
        break;
    }
    case ID_CANCEL:
        close_sheet();
        break;
    case ID_OK:
        submit();
        break;
    default:
        break;
    }
}

static void leave(void)
{
    if (!sheet.working)
        close_sheet();                  /* typed passwords go with the page */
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
        printf("settings: only root changes accounts here; Settings > Accounts asks for root's "
               "password\n");
        return 3;
    }
    char secret[PASSWORD_TEXT];
    secret[0] = '\0';
    if (!create) {
        struct account_deleted done;
        int err = account_remove(argv[2], home ? ACCOUNT_DELETE_HOME : 0, &done);
        if (err == -EBUSY)
            printf("'%s' is logged in now; nothing was changed.\n", argv[2]);
        else if (err == -EROFS)
            printf("'%s' was not deleted: the homes are released (attach them or log in "
                   "again first).\n", argv[2]);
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
               argv[2], PASSWORD_TEXT - 1);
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
    .name = "Accounts",
    .key = "accounts",
    .aliases = "users|user|account",
    .keywords = "Your account|Change Password|Password=Change Password|"
                "Accounts on this computer|Users=Accounts on this computer|Add Account|"
                "New user=Add Account|Remove account=Accounts on this computer|Log Out|"
                "Sign out=Log Out|Administrator=Accounts on this computer|"
                "root=Accounts on this computer|Home folder=Your account|Sign-in & Lock",
    .icon = ICON_USERS,
    .enter = enter,
    .view = view,
    .update = update,
    .work = work,
    .leave = leave,    .person_only = true,
};

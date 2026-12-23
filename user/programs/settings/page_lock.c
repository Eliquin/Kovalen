/*
 * page_lock.c - Sign-in & Lock (under Accounts): locking when you are
 * away, and what of yours others could see.
 *
 * LOCKING
 * Locking is the kernel's (LOGIN_LOCK, docs/SERVICES.md section 14): it
 * covers the desktop with the secure screen (`login --secure`) until
 * Ctrl+Alt+Del and your password. The desktop asks for it on Super+L, on
 * "Lock" in the panel's power menu or the Ctrl+Alt+Del menu, and also
 *   - after some minutes without a key or a mouse movement, if
 *     [lock] idle_minutes in desktop.conf says so (0 = never; the
 *     desktop counts, desktop_prefs.h has the sum) - set here;
 *   - when asked by a program: "Lock Now" sends the window protocol's
 *     WM_LOCK (wm_lock_screen()).
 *
 * PRIVACY - only what is true and can be acted on:
 *   Home folder      who may look in /home/YOU, from its permission bits
 *                    (file_stat); `chmod` in the Terminal changes them
 *   Clipboard        what is on the system clipboard (SYS_CLIPBOARD_INFO)
 *                    - it stays after the program that copied it quits -
 *                    and a button that clears it
 */
#include "settingsapp.h"
#include "desktop_prefs.h"

enum { ID_IDLE = 1, ID_LOCK_NOW, ID_CLEAR_CLIPBOARD };

static struct account_entry me;
static bool have_me;
static struct file_info home;
static bool have_home;
static struct clipboard_info clip;
static bool have_clip;

static uint32_t idle_minutes(void)
{
    return prefs_idle_minutes(settings_get_int(app.desktop, "lock", "idle_minutes", 0));
}

static void read_all(void)
{
    have_me = identity(&me) == 0;
    have_home = false;
    if (have_me) {
        char path[FILE_PATH_MAX];
        snprintf(path, sizeof path, "/home/%s", me.name);
        have_home = file_stat(path, &home) == 0;
    }
    have_clip = clipboard_info(&clip) == 0;
}

static void enter(void)
{
    read_all();
}

/* The clipboard changes when anyone copies: look once a second. */
static bool tick(void)
{
    struct clipboard_info before = clip;
    bool had = have_clip;
    have_clip = clipboard_info(&clip) == 0;
    return had != have_clip || before.sequence != clip.sequence;
}

static void clipboard_text(char *out, size_t size)
{
    if (!have_clip) {
        strlcpy(out, "unknown", size);
        return;
    }
    if (clip.formats == 0) {
        strlcpy(out, "Empty", size);
        return;
    }
    char amount[32];
    uint64_t total = 0;
    for (uint32_t i = 0; i <= CLIPBOARD_FORMATS; i++)
        if (clip.formats & (1u << i))
            total += clip.size[i];
    format_size(total, amount, sizeof amount);
    snprintf(out, size, "%s%s (%s)",
             (clip.formats & (1u << CLIPBOARD_FILES)) ? "Files" : "Text",
             (clip.flags & CLIPBOARD_CUT) ? ", to be moved" : "", amount);
}

static void view(kui_ui *ui)
{
    uint32_t minutes = idle_minutes();
    char line[96];
    if (minutes == 0)
        strlcpy(line, "It locks only when you lock it (Super+L)", sizeof line);
    else
        snprintf(line, sizeof line, "It locks after %u minute%s without a key or a mouse "
                 "movement", minutes, minutes == 1 ? "" : "s");
    part_hero(ui, ICON_LOCK, "Lock screen", line, minutes == 0 ? DOT_GREY : DOT_GOOD);

    part_heading(ui, "Locking");
    part_card_open(ui, "locking");
    static const char *const labels[PREFS_IDLE_CHOICE_COUNT] = {
        "Never", "1 min", "5", "10", "15", "30",
    };
    int choice = choice_index(prefs_idle_choices, PREFS_IDLE_CHOICE_COUNT, minutes);
    char detail[64];
    if (choice < 0)
        snprintf(detail, sizeof detail, "Now after %u minutes (set elsewhere)", minutes);
    else
        strlcpy(detail, "With no key pressed and the mouse still", sizeof detail);
    part_choices(ui, "Lock automatically", detail, ID_IDLE, labels, PREFS_IDLE_CHOICE_COUNT,
                 choice, app.desktop != NULL);
    part_line(ui);
    part_action(ui, "Lock Now", "Super+L does the same, anywhere", "Lock Now", ID_LOCK_NOW, 0,
                PART_PRIMARY, !wm_standalone());
    part_close(ui);
    part_note(ui, wm_standalone()
                      ? "The desktop is not running: there is no lock screen now."
                      : "Your programs keep running while the screen is locked. Only your "
                        "password opens it - the kernel checks it, and a wrong one makes you "
                        "wait as at the login screen.");

    part_heading(ui, "Privacy");
    part_card_open(ui, "privacy");
    char home_text[48], clip_text[64], home_detail[96];
    strlcpy(home_text, have_home ? home_privacy_text(home.mode) : "Unknown", sizeof home_text);
    clipboard_text(clip_text, sizeof clip_text);
    snprintf(home_detail, sizeof home_detail, "Who can open your files in /home/%s",
             have_me ? me.name : "?");
    part_value(ui, "Home folder", home_detail, home_text);
    part_line(ui);
    char clip_detail[128];
    snprintf(clip_detail, sizeof clip_detail,
             "%s. It stays after the program that copied it closes", clip_text);
    part_action(ui, "Clipboard", clip_detail, "Clear", ID_CLEAR_CLIPBOARD, 0, PART_NORMAL,
                have_clip && clip.formats != 0);
    part_close(ui);
    part_note(ui, "Root can open every folder. To change who may look in your home folder, "
                  "use 'chmod' in the Terminal (e.g. 'chmod 700 ~' for only you).");
}

static void update(int id, int choice, const struct kui_msg *m)
{
    (void)m;
    switch (id) {
    case ID_IDLE:
        if (app.desktop != NULL && choice >= 0 && choice < PREFS_IDLE_CHOICE_COUNT &&
            prefs_idle_choices[choice] != idle_minutes()) {
            settings_set_int(app.desktop, "lock", "idle_minutes", prefs_idle_choices[choice]);
            if (app_save_desktop())
                app_toast(false, choice == 0 ? "The screen no longer locks by itself."
                                             : "The screen locks when you are away.");
        }
        break;
    case ID_LOCK_NOW: {
        int err = wm_lock_screen();
        if (err < 0)
            app_toast(true, "The screen could not be locked: %s.", error_name(err));
        break;
    }
    case ID_CLEAR_CLIPBOARD: {
        int err = clipboard_clear_raw(0);
        if (err < 0)
            app_toast(true, "The clipboard could not be cleared: %s.", error_name(err));
        else
            app_toast(false, "The clipboard is empty now.");
        have_clip = clipboard_info(&clip) == 0;
        break;
    }
    default:
        break;
    }
}

const struct page page_lock = {
    .name = "Sign-in & Lock",
    .key = "accounts/lock",
    .aliases = "lock|sign-in|signin",
    .keywords = "Lock automatically|Auto lock=Lock automatically|Idle=Lock automatically|"
                "Screen saver=Lock automatically|Lock Now|Lock the screen=Lock Now|"
                "Super+L=Lock Now|Password=Locking|Privacy|Home folder|Clipboard|"
                "Permissions=Home folder",
    .icon = ICON_LOCK,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,    .person_only = true,
};

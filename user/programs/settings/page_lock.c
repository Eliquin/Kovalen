/*
 * page_lock.c - Lock Screen & Privacy: locking when you are away, and
 * what of yours others could see.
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

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    uint32_t minutes = idle_minutes();
    char line[96];
    if (minutes == 0)
        strlcpy(line, "It locks only when you lock it (Super+L)", sizeof line);
    else
        snprintf(line, sizeof line, "It locks after %u minute%s without a key or a mouse "
                 "movement", minutes, minutes == 1 ? "" : "s");
    y = draw_hero(s, x, y, w, ICON_LOCK, "Lock screen", line,
                  minutes == 0 ? COLOR_TEXT_3 : COLOR_GOOD);
    y += GAP_SECTION - GAP_AFTER_CARD;

    y = draw_heading(s, x, y, w, "Locking");
    static const char *const labels[PREFS_IDLE_CHOICE_COUNT] = {
        "Never", "1 min", "5", "10", "15", "30",
    };
    int choice = choice_index(prefs_idle_choices, PREFS_IDLE_CHOICE_COUNT, minutes);
    int32_t seg_w = segmented_width(labels, PREFS_IDLE_CHOICE_COUNT);
    bool narrow = w - seg_w - 2 * CARD_PAD < 200;
    int32_t row_h = narrow ? 92 : 60;
    struct gfx_rect card = gfx_rect_make(x, y, w, row_h + 56);
    draw_card(s, card);
    char detail[64];
    if (choice < 0)
        snprintf(detail, sizeof detail, "Now after %u minutes (set elsewhere)", minutes);
    else
        strlcpy(detail, "With no key pressed and the mouse still", sizeof detail);
    draw_row(s, gfx_rect_make(x, y, narrow ? w : w - seg_w - 20, narrow ? 50 : row_h),
             "Lock automatically", detail, NULL);
    anchor_add("Lock automatically", gfx_rect_make(x, y, w, row_h));
    ui_segmented(s, x + w - CARD_PAD, narrow ? y + 66 : y + row_h / 2, ID_IDLE, labels,
                 PREFS_IDLE_CHOICE_COUNT, choice, app.desktop != NULL);
    y += row_h;
    draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
    int32_t bw = button_width("Lock Now");
    draw_row(s, gfx_rect_make(x, y, w - bw - 20, 56), "Lock the screen now",
             "Super+L does the same, anywhere", NULL);
    struct gfx_rect lock = gfx_rect_make(x + w - CARD_PAD - bw, y + 13, bw, LOOK_BUTTON_H);
    ui_button(s, lock, ID_LOCK_NOW, 0, "Lock Now", BUTTON_PRIMARY, !wm_standalone());
    anchor_add("Lock Now", gfx_rect_make(x, y, w, 56));
    y += 56 + GAP_AFTER_CARD;
    y = draw_note(s, x, y, w,
                  wm_standalone()
                      ? "The desktop is not running: there is no lock screen now."
                      : "Your programs keep running while the screen is locked. Only your "
                        "password opens it - the kernel checks it, and a wrong one makes you "
                        "wait as at the login screen.") + GAP_SECTION;

    y = draw_heading(s, x, y, w, "Privacy");
    char home_text[48], clip_text[64];
    strlcpy(home_text, have_home ? home_privacy_text(home.mode) : "unknown", sizeof home_text);
    clipboard_text(clip_text, sizeof clip_text);
    card = gfx_rect_make(x, y, w, 56 + 56);
    draw_card(s, card);
    char home_label[48];
    snprintf(home_label, sizeof home_label, "Home folder /home/%s", have_me ? me.name : "?");
    draw_row(s, gfx_rect_make(x, y, w, 56), home_label, "Who can open your files", home_text);
    anchor_add("Home folder", gfx_rect_make(x, y, w, 56));
    y += 56;
    draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
    int32_t cw = button_width("Clear");
    draw_row(s, gfx_rect_make(x, y, w - cw - 20, 56), "Clipboard",
             "Stays after the program that copied it closes", clip_text);
    ui_button(s, gfx_rect_make(x + w - CARD_PAD - cw, y + 13, cw, LOOK_BUTTON_H),
              ID_CLEAR_CLIPBOARD, 0, "Clear", BUTTON_NORMAL, have_clip && clip.formats != 0);
    y += 56 + GAP_AFTER_CARD;
    y = draw_note(s, x, y, w,
                  "Root can open every folder. To change who may look in your home folder, "
                  "use 'chmod' in the Terminal (e.g. 'chmod 700 ~' for only you).");
    return y - area.y;
}

static void activate(int id, int value)
{
    switch (id) {
    case ID_IDLE:
        if (value >= 0 && value < PREFS_IDLE_CHOICE_COUNT &&
            prefs_idle_choices[value] != idle_minutes()) {
            settings_set_int(app.desktop, "lock", "idle_minutes", prefs_idle_choices[value]);
            if (app_save_desktop())
                app_toast(false, value == 0 ? "The screen no longer locks by itself."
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
    app_redraw();
}

const struct page page_lock = {
    .name = "Lock Screen & Privacy",
    .key = "lock",
    .keywords = "Lock automatically|Auto lock=Lock automatically|Idle=Lock automatically|"
                "Screen saver=Lock automatically|Lock Now|Lock the screen=Lock Now|"
                "Super+L=Lock Now|Password=Locking|Privacy|Home folder|Clipboard|"
                "Permissions=Home folder",
    .icon = ICON_LOCK,
    .group_end = true,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .tick = tick,
};

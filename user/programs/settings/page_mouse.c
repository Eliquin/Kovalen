/*
 * page_mouse.c - Mouse & Touchpad: how the pointer moves and clicks.
 *
 * THREE SETTINGS, applied by the kernel's input hub (src/input/input.c,
 * SYS_INPUT_CONFIG in abi/input.h) to every event before any program
 * sees it:
 *   Pointer speed     a relative mouse's movements times 25 % ... 400 %
 *   Left-handed       the left and right buttons swapped
 *   Natural scrolling the wheel turns the page the other way
 *
 * The kernel keeps them only while it runs, so they are also written to
 * the desktop's settings ([mouse] in desktop.conf, desktop_prefs.h): the
 * desktop sets them again after each login, from the settings of whoever
 * logged in. Changing one here does both at once - the kernel now (you
 * feel it immediately), the settings for next time. Who may: root and
 * the person logged in (the kernel answers -EPERM to anyone else, and the
 * page says so).
 *
 * WHAT ISN'T HERE
 * A virtual machine's absolute pointer (VMware's, QEMU's USB tablet)
 * is wherever the pointer of the computer around it is; its speed is
 * set there, not here - the page says when that is the pointer in use. Kovalen has no touchpad driver
 * (a touchpad works as a PS/2 mouse), so there are no tap-to-click or
 * two-finger settings: they would do nothing.
 *
 * THE DEVICES
 * SYS_INPUT_STATE says which pointing devices the kernel found and
 * counts their events.
 */
#include "settingsapp.h"
#include "desktop_prefs.h"

enum { ID_SPEED = 1, ID_LEFT_HANDED, ID_NATURAL, ID_RESET };

#define SPEED_STEP     5            /* per cent, the slider's step        */
#define SAVE_EVERY_MS  300          /* while dragging                      */

static struct input_config config;
static bool have_config;
static struct input_state state;
static bool have_state;
static uint64_t last_save_ms;

static void read_all(void)
{
    have_config = input_config_get(&config) == 0;
    have_state = input_state(&state) == 0;
}

static void enter(void)
{
    read_all();
}

static bool tick(void)
{
    struct input_config c = config;
    struct input_state st = state;
    read_all();
    return c.pointer_speed != config.pointer_speed || c.flags != config.flags ||
           st.pointer_events != state.pointer_events || st.devices != state.devices;
}

static bool save_pending;

/* Tell the kernel (now) and the settings (at most every SAVE_EVERY_MS
 * while the slider moves; work() saves the last value). */
static void apply(struct input_config want)
{
    int err = input_config_set(&want);
    if (err < 0) {
        if (err == -EPERM)
            app_toast(true, "Only the person logged in (or root) may change the mouse.");
        else
            app_toast(true, "The mouse could not be changed: %s.", error_name(err));
        return;
    }
    config = want;
    have_config = true;
    if (app.desktop == NULL)
        return;
    settings_set_int(app.desktop, "mouse", "speed", want.pointer_speed);
    settings_set_bool(app.desktop, "mouse", "left_handed",
                      (want.flags & INPUT_CONFIG_LEFT_HANDED) != 0);
    settings_set_bool(app.desktop, "mouse", "natural_scroll",
                      (want.flags & INPUT_CONFIG_NATURAL_SCROLL) != 0);
    if (!settings_dirty(app.desktop))
        return;
    uint64_t now = uptime_ms();
    if (now - last_save_ms >= SAVE_EVERY_MS) {
        last_save_ms = now;
        save_pending = false;
        app_save_desktop();
    } else {
        save_pending = true;
        app_work_soon();
    }
}

static uint64_t work(uint64_t now)
{
    if (!save_pending)
        return UINT64_MAX;
    if (now - last_save_ms < SAVE_EVERY_MS)
        return last_save_ms + SAVE_EVERY_MS;
    save_pending = false;
    last_save_ms = now;
    if (app.desktop != NULL && settings_dirty(app.desktop))
        app_save_desktop();
    return UINT64_MAX;
}

static void view(kui_ui *ui)
{
    uint32_t d = have_state ? state.devices : 0;
    bool absolute = (d & INPUT_DEVICE_ABSOLUTE) != 0;

    part_heading(ui, "Pointer");
    /* The person's alone (audit 17): left-handed or a crawling pointer
     * takes the pointer from them. */
    part_card_open_flags(ui, "pointer", KUI_PERSON_ONLY);
    char value[48];
    snprintf(value, sizeof value, "%u %% (100 %% is as the device moves)",
             have_config ? config.pointer_speed : INPUT_SPEED_DEFAULT);
    part_slider(ui, "Pointer speed", value, ID_SPEED,
                (int32_t)(have_config ? config.pointer_speed : INPUT_SPEED_DEFAULT),
                (int32_t)INPUT_SPEED_MIN, (int32_t)INPUT_SPEED_MAX, SPEED_STEP, have_config);
    part_line(ui);
    bool left = have_config && (config.flags & INPUT_CONFIG_LEFT_HANDED);
    bool natural = have_config && (config.flags & INPUT_CONFIG_NATURAL_SCROLL);
    part_switch(ui, "Left-handed", "Click with the right button, open menus with the left",
                ID_LEFT_HANDED, left, have_config);
    part_line(ui);
    part_switch(ui, "Natural scrolling", "The page follows the wheel, as on a touch screen",
                ID_NATURAL, natural, have_config);
    part_line(ui);
    bool changed = have_config && (config.pointer_speed != INPUT_SPEED_DEFAULT ||
                                   config.flags != 0);
    part_action(ui, "Restore defaults", "100 % speed, the left button primary, the usual "
                "scrolling", "Restore", ID_RESET, 0, PART_NORMAL, changed);
    part_close(ui);
    part_note(ui, absolute
                      ? "The pointer in use now is the virtual machine's absolute pointer: it "
                        "is wherever your own computer's pointer is, so its speed is set on "
                        "your computer. The buttons and the wheel follow the settings here."
                      : "Changes apply at once, to every program. They are kept with your "
                        "settings and set again each time you log in.");

    part_heading(ui, "Devices");
    char mouse[96], events[32], lost[32];
    if (absolute)
        snprintf(mouse, sizeof mouse, "Absolute pointer (virtual machine)%s",
                 (d & INPUT_DEVICE_WHEEL) ? ", with a wheel" : "");
    else if (d & INPUT_DEVICE_MOUSE)
        snprintf(mouse, sizeof mouse, "PS/2 mouse, %s",
                 (d & INPUT_DEVICE_5BUTTONS) ? "wheel and 5 buttons"
                 : (d & INPUT_DEVICE_WHEEL) ? "wheel and 3 buttons" : "3 buttons");
    else
        strlcpy(mouse, "None found", sizeof mouse);
    format_count(have_state ? state.pointer_events : 0, events, sizeof events);
    format_count(have_state ? state.dropped_events : 0, lost, sizeof lost);
    const char *const labels[] = { "Pointing device", "Pointer events since start-up",
                                   "Events lost (a slow program)", "Touchpad" };
    const char *const values[] = { mouse, events, lost, "Works as a mouse" };
    part_table(ui, "devices", labels, values, 4);
    part_note(ui, "Kovalen has no touchpad driver: a laptop's touchpad works as a PS/2 mouse, "
                  "so tapping and two-finger gestures are not available.");
}

static void update(int id, int choice, const struct kui_msg *m)
{
    (void)choice;
    if (!have_config || app_refuse_agent(m, "the mouse"))
        return;
    struct input_config want = config;
    switch (id) {
    case ID_SPEED: {
        int64_t speed = m->value;
        if (speed < INPUT_SPEED_MIN)
            speed = INPUT_SPEED_MIN;
        if (speed > INPUT_SPEED_MAX)
            speed = INPUT_SPEED_MAX;
        want.pointer_speed = (uint32_t)speed;
        break;
    }
    case ID_LEFT_HANDED:
        want.flags = m->value != 0 ? want.flags | INPUT_CONFIG_LEFT_HANDED
                                   : want.flags & ~INPUT_CONFIG_LEFT_HANDED;
        break;
    case ID_NATURAL:
        want.flags = m->value != 0 ? want.flags | INPUT_CONFIG_NATURAL_SCROLL
                                   : want.flags & ~INPUT_CONFIG_NATURAL_SCROLL;
        break;
    case ID_RESET:
        want = prefs_input_config(INPUT_SPEED_DEFAULT, false, false);
        break;
    default:
        return;
    }
    if (memcmp(&want, &config, sizeof want) != 0)
        apply(want);
}

const struct page page_mouse = {
    .name = "Mouse & Touchpad",
    .key = "devices/mouse",
    .aliases = "mouse|touchpad",
    .keywords = "Pointer speed|Speed=Pointer speed|Acceleration=Pointer speed|"
                "Left-handed|Swap buttons=Left-handed|Primary button=Left-handed|"
                "Natural scrolling|Scroll direction=Natural scrolling|Wheel=Natural scrolling|"
                "Touchpad|Pointing device|Restore defaults",
    .icon = ICON_MOUSE,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
    .work = work,
};

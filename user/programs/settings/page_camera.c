/*
 * page_camera.c - Camera (under Privacy & Security): the one switch that
 * turns the camera off for everything, and the apps that asked for it,
 * with the answer the person gave each.
 *
 * Who may use the camera is the kernel's (abi/camera.h; docs/CAMERA.md):
 * a program asks once (CAMERA_ASK), the person answers in the system's
 * question window (portalk camera), and the answer is kept per account
 * and app in the security store, where no program can write. This page
 * only ever narrows it, as the microphone's does:
 *
 *   Camera     the switch: off, no program gets a picture (CAMERA_SWITCH;
 *              a camera that is on goes off at once, light and all);
 *              kept across restarts. Turning it back on is the person's
 *   Turn off   the app may not use the camera any more (CAMERA_SET deny);
 *              a picture it has open ends at once
 *   Forget     the answer goes (CAMERA_SET forget): the app is asked again
 *
 * Allowing is not here on purpose: only the question window allows, when
 * the app itself asks. The page is the person's alone (person_only): an
 * agent may read it but not change it (and has no SYS_CAMERA at all).
 */
#include "settingsapp.h"

enum { ID_SWITCH = 1, ID_TURN_OFF, ID_FORGET };

static struct {
    bool  known;                        /* the kernel answered             */
    int   error;                        /* why it didn't                   */
    struct camera_info info;
    struct camera_app apps[CAMERA_APPS_MAX];
    size_t count;
} cam;

static void refresh(void)
{
    int err = camera_info(&cam.info);
    long n = err < 0 ? err : camera_apps(cam.apps, CAMERA_APPS_MAX);
    cam.known = err == 0 && n >= 0;
    cam.error = err < 0 ? err : n < 0 ? (int)n : 0;
    cam.count = n > 0 ? ((size_t)n < CAMERA_APPS_MAX ? (size_t)n : CAMERA_APPS_MAX) : 0;
    cam.info.device[sizeof cam.info.device - 1] = '\0';
    cam.info.user[sizeof cam.info.user - 1] = '\0';
    for (size_t i = 0; i < cam.count; i++)
        cam.apps[i].subject[sizeof cam.apps[i].subject - 1] = '\0';
}

static void enter(void)
{
    refresh();
}

static bool tick(void)
{
    struct camera_info before = cam.info;
    size_t count = cam.count;
    struct camera_app first = count > 0 ? cam.apps[0] : (struct camera_app){ 0 };
    refresh();
    /* last_ns and the like move without anything shown changing: compare
     * what is shown. */
    return before.flags != cam.info.flags || before.streams != cam.info.streams ||
           strcmp(before.device, cam.info.device) != 0 || strcmp(before.user, cam.info.user) != 0 ||
           count != cam.count || (count > 0 && memcmp(&first, &cam.apps[0], sizeof first) != 0) ||
           cam.count > 1;
}

/* "cameraapp (installed app)", "sometool (system program)", "/home/ana/x". */
static void subject_words(const char *s, char *out, size_t size)
{
    if (strncmp(s, "app:", 4) == 0)
        snprintf(out, size, "%s (installed app)", s + 4);
    else if (strncmp(s, "bin:", 4) == 0)
        snprintf(out, size, "%s (system program)", s + 4);
    else if (strncmp(s, "path:", 5) == 0)
        snprintf(out, size, "%s", s + 5);
    else
        snprintf(out, size, "%s", s);
}

static void view(kui_ui *ui)
{
    bool present = cam.known && (cam.info.flags & CAMERA_PRESENT);
    bool off = (cam.info.flags & CAMERA_OFF) != 0;
    char line[128];
    if (!cam.known)
        snprintf(line, sizeof line, "Kovalen could not say: %s", error_name(cam.error));
    else if (off && (cam.info.flags & CAMERA_SWITCH_UNREAD))
        strlcpy(line, "Off: the saved camera switch can't be read yet", sizeof line);
    else if (off)
        strlcpy(line, "Off: no app can use the camera", sizeof line);
    else if (!present)
        strlcpy(line, "No camera Kovalen can use is connected", sizeof line);
    else if (cam.info.flags & CAMERA_BROKEN)
        strlcpy(line, "The camera failed; it works again after it is plugged in again",
                sizeof line);
    else if (cam.info.streams > 0)
        snprintf(line, sizeof line, "In use by %s: %s",
                 cam.info.user[0] ? cam.info.user : "a program", cam.info.device);
    else if (cam.info.flags & CAMERA_SHUTTER)
        snprintf(line, sizeof line, "On, privacy shutter closed: %s", cam.info.device);
    else
        snprintf(line, sizeof line, "On: %s", cam.info.device);
    part_hero(ui, ICON_CAMERA, "Camera", line,
              off ? DOT_WARNING
              : !present || (cam.info.flags & CAMERA_BROKEN) ? DOT_GREY : DOT_GOOD);

    part_heading(ui, "Camera");
    part_card_open(ui, "camera");
    part_switch(ui, "Camera",
                "Off: no app gets a picture, and a camera that is on goes off at once. "
                "Kept after a restart", ID_SWITCH, !off, cam.known);
    part_close(ui);

    part_heading(ui, "Apps");
    part_card_open(ui, "apps");
    if (cam.count == 0)
        part_value(ui, "No app has asked yet",
                   "An app asks the first time it wants the camera", "");
    bool many_accounts = false;
    for (size_t i = 1; i < cam.count; i++)
        many_accounts |= cam.apps[i].uid != cam.apps[0].uid;
    for (size_t i = 0; i < cam.count; i++) {
        const struct camera_app *a = &cam.apps[i];
        bool allowed = (a->flags & CAMERA_APP_ALLOWED) != 0;
        char label[80], detail[96];
        subject_words(a->subject, label, sizeof label);
        char account[24] = "";
        if (many_accounts)                      /* root sees every account's */
            snprintf(account, sizeof account, " (account %u)", a->uid);
        snprintf(detail, sizeof detail, "%s%s%s", allowed ? "Allowed" : "Not allowed",
                 (a->flags & CAMERA_APP_IN_USE) ? " - using the camera now" : "", account);
        if (i > 0)
            part_line(ui);
        part_row_open(ui, label, detail);
        if (allowed)
            part_button(ui, "Turn off", ID_TURN_OFF, (int)i, PART_NORMAL, true);
        part_button(ui, "Forget", ID_FORGET, (int)i, PART_NORMAL, true);
        part_close(ui);
    }
    part_close(ui);
    part_note(ui, "Apps ask the first time they want the camera, in a window of the system's; "
                  "only that window allows. Turn off ends an app's picture at once. Forget "
                  "means it is asked again. Whenever any app has the camera on, a pill at the "
                  "top of the screen says which, and turns it off with one click. On laptops "
                  "with a camera switch or a privacy shutter, that cuts the picture too.");
}

static void set_app(size_t i, bool deny)
{
    if (i >= cam.count)
        return;
    char words[80];
    subject_words(cam.apps[i].subject, words, sizeof words);
    int err = camera_set(cam.apps[i].subject, deny, cam.apps[i].uid);
    if (err == -EPERM)
        app_toast(true, "Only the person logged in may change %s, in Settings started from "
                  "the desktop.", words);
    else if (err < 0)
        app_toast(true, "%s could not be changed: %s.", words, error_name(err));
    else
        app_toast(false, deny ? "%s may not use the camera any more." : "%s will be asked again.",
                  words);
    refresh();
}

static void update(int id, int choice, const struct kui_msg *m)
{
    switch (id) {
    case ID_SWITCH: {
        int err = camera_switch(m->value == 0);
        if (err == -EPERM)
            app_toast(true, "Only the person logged in may turn the camera back on, in "
                      "Settings started from the desktop.");
        else if (err < 0)
            app_toast(true, "The camera could not be switched: %s.", error_name(err));
        refresh();
        break;
    }
    case ID_TURN_OFF:
        if (choice >= 0)
            set_app((size_t)choice, true);
        break;
    case ID_FORGET:
        if (choice >= 0)
            set_app((size_t)choice, false);
        break;
    default:
        break;
    }
}

const struct page page_camera = {
    .name = "Camera",
    .key = "privacy/camera",
    .aliases = "camera|webcam",
    .keywords = "Camera=Camera|Webcam=Camera|Turn off the camera=Camera|Permissions=Apps|"
                "Turn off=Apps|Forget=Apps|Video=Camera",
    .icon = ICON_CAMERA,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
    .person_only = true,
};

/*
 * camera - the camera (docs/CAMERA.md; abi/camera.h).
 *
 *   camera                    the camera's state: there or not, its name,
 *                             the switch, its privacy shutter, who uses it
 *   camera report             what the USB cameras offer (root): every
 *                             USB video device, its interfaces, alternate
 *                             settings, endpoints, formats, sizes and
 *                             speeds, its privacy shutter, and a verdict -
 *                             what the owner sends back from new hardware
 *   camera off                the camera switch: off for every program
 *   camera apps               the programs that were asked, with the answer
 *   camera forget SUBJECT     ask again next time ("app:cameraapp", ...)
 *   camera deny SUBJECT       refuse from now on, without asking
 *   camera stop PID           end a program's picture now
 *
 * Allowing is not here on purpose, nor turning the camera back on,
 * forgetting or denying another program: those are the person's own, in
 * Settings > Privacy > Camera (a command runs as the person's account but
 * is not the person; the kernel refuses it with -EPERM and this says where
 * to go). Turning the camera off, `camera stop` and the state are for
 * everyone. The kernel decides every rule; this prints its refusals as
 * they are.
 */
#include "command.h"
#include "lib/errno.h"

static struct command c = {
    .name = "camera",
    .group = HELP_GROUP_HARDWARE,
    .usage = "camera [report | off | on | apps | forget SUBJECT | deny SUBJECT | stop PID]",
    .about = "The camera: its state, the USB report, the camera switch and the programs\n"
             "allowed to use it.",
    .options = COMMAND_JSON,
};

static const char *access_word(uint32_t access)
{
    switch (access) {
    case CAMERA_ACCESS_ALLOWED:   return "allowed";
    case CAMERA_ACCESS_DENIED:    return "denied";
    case CAMERA_ACCESS_NOT_ASKED: return "not asked";
    case CAMERA_ACCESS_ASKING:    return "asking";
    case CAMERA_ACCESS_QUIET:     return "quiet";
    case CAMERA_ACCESS_REFUSED:   return "refused";
    default:                      return "?";
    }
}

static void say_error(long err, const char *what)
{
    if (err == -EPERM)
        command_error(&c, (int)err, "%s: not allowed for this account", what);
    else if (err == -EACCES)
        command_error(&c, (int)err, "%s: an agent may not use the camera", what);
    else
        command_error(&c, (int)err, "%s: %s", what, error_name((int)err));
}

static int show_state(void)
{
    struct camera_info info;
    int err = camera_info(&info);
    if (err < 0) {
        say_error(err, "can't read the camera's state");
        return command_end(&c);
    }
    struct camera_entry who[CAMERA_LIST_MAX];
    long n = camera_list(who, CAMERA_LIST_MAX);
    if (n < 0) {
        say_error(n, "can't list who uses the camera");
        return command_end(&c);
    }
    size_t shown = (size_t)n < CAMERA_LIST_MAX ? (size_t)n : CAMERA_LIST_MAX;
    bool present = (info.flags & CAMERA_PRESENT) != 0;
    if (c.json) {
        json_bool(&c, "present", present);
        json_string(&c, "device", info.device);
        json_bool(&c, "off", (info.flags & CAMERA_OFF) != 0);
        json_bool(&c, "switch_unread", (info.flags & CAMERA_SWITCH_UNREAD) != 0);
        json_bool(&c, "shutter_closed", (info.flags & CAMERA_SHUTTER) != 0);
        json_bool(&c, "broken", (info.flags & CAMERA_BROKEN) != 0);
        json_bool(&c, "in_use", (info.flags & CAMERA_IN_USE) != 0);
        json_uint(&c, "opened_since_boot", info.opened);
        json_array(&c, "users");
        for (size_t i = 0; i < shown; i++) {
            json_object(&c, NULL);
            json_int(&c, "pid", who[i].pid);
            json_uint(&c, "uid", who[i].uid);
            json_string(&c, "name", who[i].name);
            json_string(&c, "subject", who[i].subject);
            json_bool(&c, "ended", who[i].streams == 0);
            json_end_object(&c);
        }
        json_end_array(&c);
        json_string(&c, "this_program", info.subject);
        json_string(&c, "access", access_word(info.access));
        json_string(&c, "rule", info.rule);
        return command_end(&c);
    }
    if (!present) {
        command_print(&c, "Camera: %s ('sudo camera report' says why)\n",
                      info.device[0] ? "found, but its picture can't be shown"
                      : (info.flags & CAMERA_BROKEN) ? "failed and let go"
                      : "none");
        if (info.flags & CAMERA_SWITCH_UNREAD)
            command_print(&c, "  The saved camera switch can't be read yet: off until it can.\n");
        else if (info.flags & CAMERA_OFF)
            command_print(&c, "  The camera switch is off.\n");
        return command_end(&c);
    }
    command_print(&c, "Camera: %s%s%s\n", info.device,
                  (info.flags & CAMERA_SWITCH_UNREAD) ? ", off (its switch can't be read yet)"
                  : (info.flags & CAMERA_OFF) ? ", switched off" : "",
                  (info.flags & CAMERA_SHUTTER) ? ", privacy shutter closed" : "");
    if (shown == 0)
        command_print(&c, "  Nobody uses it now.\n");
    for (size_t i = 0; i < shown; i++)
        command_print(&c, "  %s: %s (pid %ld, %s, uid %u)\n",
                      who[i].streams > 0 ? "In use by" : "Ended just now", who[i].name,
                      (long)who[i].pid, who[i].subject, who[i].uid);
    return command_end(&c);
}

static int show_report(void)
{
    char *text = malloc(CAMERA_REPORT_MAX);
    if (text == NULL) {
        command_error(&c, -ENOMEM, "out of memory");
        return command_end(&c);
    }
    long n = camera_report(text, CAMERA_REPORT_MAX);
    if (n == -EPERM)
        command_error(&c, (int)n, "only root may read the report ('sudo camera report')");
    else if (n == -EACCES)
        command_error(&c, (int)n, "an agent may not read the camera's report");
    else if (n < 0 && n != -ERANGE)
        say_error(n, "no report");
    else if (c.json) {
        json_string(&c, "report", text);
        json_bool(&c, "cut", n == -ERANGE);
    } else {
        command_write(&c, text, strlen(text));
        if (n == -ERANGE)
            command_print(&c, "(cut: longer than %u bytes)\n", CAMERA_REPORT_MAX);
    }
    free(text);
    return command_end(&c);
}

static int show_apps(void)
{
    static struct camera_app apps[CAMERA_APPS_MAX];
    long n = camera_apps(apps, CAMERA_APPS_MAX);
    if (n < 0) {
        say_error(n, "can't list the programs");
        return command_end(&c);
    }
    size_t shown = (size_t)n < CAMERA_APPS_MAX ? (size_t)n : CAMERA_APPS_MAX;
    if (c.json) {
        json_array(&c, "apps");
        for (size_t i = 0; i < shown; i++) {
            json_object(&c, NULL);
            json_string(&c, "subject", apps[i].subject);
            json_uint(&c, "uid", apps[i].uid);
            json_bool(&c, "allowed", (apps[i].flags & CAMERA_APP_ALLOWED) != 0);
            json_bool(&c, "in_use", (apps[i].flags & CAMERA_APP_IN_USE) != 0);
            json_end_object(&c);
        }
        json_end_array(&c);
        return command_end(&c);
    }
    if (shown == 0)
        command_print(&c, "No program has asked for the camera.\n");
    for (size_t i = 0; i < shown; i++)
        command_print(&c, "%-8s %s (uid %u)%s\n",
                      (apps[i].flags & CAMERA_APP_ALLOWED) ? "allowed" : "denied",
                      apps[i].subject, apps[i].uid,
                      (apps[i].flags & CAMERA_APP_IN_USE) ? ", using it now" : "");
    return command_end(&c);
}

static int set_subject(const char *subject, bool deny)
{
    struct account_entry me;
    int err = identity(&me);
    if (err < 0) {
        say_error(err, "who am I");
        return command_end(&c);
    }
    err = camera_set(subject, deny, me.uid);
    if (err == -ENOENT)
        command_error(&c, err, "%s was never asked for the camera", subject);
    else if (err == -EINVAL)
        command_error(&c, err, "'%s' is not a program's name here (app:NAME, bin:NAME or "
                               "path:/PATH)", subject);
    else if (err == -EPERM)
        command_error(&c, err, "only the person can %s, in Settings > Privacy > Camera",
                      deny ? "deny another program" : "forget an answer");
    else if (err < 0)
        say_error(err, deny ? "can't deny it" : "can't forget it");
    else if (!c.json)
        command_print(&c, deny ? "%s may not use the camera any more.\n"
                               : "%s will be asked again next time.\n", subject);
    return command_end(&c);
}

static int set_switch(bool off)
{
    int err = camera_switch(off);
    if (err == -EPERM)
        command_error(&c, err, "only the person can turn the camera back on, in "
                               "Settings > Privacy > Camera");
    else if (err < 0)
        say_error(err, "can't switch the camera");
    else if (!c.json)
        command_print(&c, off ? "Camera off: no program gets a picture.\n" : "Camera on.\n");
    return command_end(&c);
}

/* ----------------------------------------------------------- selftest -- */

static int selftest(void)
{
    int failures = 0;
    static char out[COMMAND_OUT_SIZE];
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    const char *plain[] = { "camera" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Camera:"), "the state");
    const char *json[] = { "camera", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"present\":") &&
                            command_contains(out, "\"rule\":\""), "--json");
    const char *report[] = { "camera", "report" };
    int r = command_run_capture(report, 2, out, sizeof out);
    COMMAND_CHECK(failures, root ? r == 0 && command_contains(out, "Verdict:")
                                 : r == 1 && command_contains(out, "only root"),
                  "the report (root), or refused");
    const char *apps[] = { "camera", "apps" };
    COMMAND_CHECK(failures, command_run_capture(apps, 2, out, sizeof out) == 0, "apps");
    const char *bad_subject[] = { "camera", "deny", "no such thing" };
    COMMAND_CHECK(failures, command_run_capture(bad_subject, 3, out, sizeof out) == 1 &&
                            command_contains(out, "not a program's name"), "a bad subject");
    const char *forget[] = { "camera", "forget", "app:never-asked-here" };
    COMMAND_CHECK(failures, command_run_capture(forget, 3, out, sizeof out) == 1 &&
                            command_contains(out, "Settings > Privacy > Camera"),
                  "forget: the person's own");
    const char *on[] = { "camera", "on" };
    COMMAND_CHECK(failures, command_run_capture(on, 2, out, sizeof out) == 1 &&
                            command_contains(out, "Settings > Privacy > Camera"),
                  "on: the person's own");
    const char *bad[] = { "camera", "sideways" };
    COMMAND_CHECK(failures, command_run_capture(bad, 2, out, sizeof out) == 2, "usage");
    const char *pid[] = { "camera", "stop", "x1" };
    COMMAND_CHECK(failures, command_run_capture(pid, 3, out, sizeof out) == 2, "stop needs a pid");
    printf("camera selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    const char *word = argc >= 2 ? argv[1] : "";
    if (argc == 1)
        return show_state();
    if (strcmp(word, "report") == 0 && argc == 2)
        return show_report();
    if (strcmp(word, "apps") == 0 && argc == 2)
        return show_apps();
    if ((strcmp(word, "off") == 0 || strcmp(word, "on") == 0) && argc == 2)
        return set_switch(strcmp(word, "off") == 0);
    if ((strcmp(word, "forget") == 0 || strcmp(word, "deny") == 0) && argc == 3)
        return set_subject(argv[2], strcmp(word, "deny") == 0);
    if (strcmp(word, "stop") == 0 && argc == 3) {
        long pid = 0;
        const char *d = argv[2];
        for (; *d >= '0' && *d <= '9' && pid < 1000000000L; d++)
            pid = pid * 10 + (*d - '0');
        if (*argv[2] == '\0' || *d != '\0' || pid <= 0)
            return command_usage(&c, "stop needs a process number");
        int err = camera_stop(pid);
        if (err == -ESRCH)
            command_error(&c, err, "pid %ld is not using the camera", pid);
        else if (err < 0)
            say_error(err, "can't stop it");
        else if (!c.json)
            command_print(&c, "Stopped pid %ld's camera.\n", pid);
        return command_end(&c);
    }
    return command_usage(&c, "no such part");
}

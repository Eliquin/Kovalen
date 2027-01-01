/*
 * audio - the microphone (docs/AUDIO.md; abi/audio.h THE MICROPHONE).
 *
 *   audio                     the microphone's state: there or not, where
 *                             it records from, muted, who records now
 *   audio report              what the sound hardware offers for recording
 *                             (root): the codec's input pins, its ADCs and
 *                             their paths, the DSP and the NHLT table -
 *                             what the owner sends back from new hardware
 *   audio mute on|off         the one switch for every recording
 *   audio apps                the programs that were asked, with the answer
 *   audio forget SUBJECT      ask again next time ("app:recorder", ...)
 *   audio deny SUBJECT        refuse from now on, without asking
 *   audio stop PID            end a program's recording now
 *
 * Allowing is not here on purpose: a program may record only after the
 * person said yes in the system's question window (portalk mic), never
 * because something typed a command. Nor are un-muting, forgetting and
 * denying another program: those are the person's own, in Settings >
 * Privacy > Microphone - a command runs as the person's account but is
 * not the person, so the kernel refuses it (-EPERM) and this says where
 * to go instead. Muting, `audio stop` and the state are for everyone.
 * The kernel decides every rule; this prints its refusals as they are.
 */
#include "command.h"
#include "lib/errno.h"

static struct command c = {
    .name = "audio",
    .group = HELP_GROUP_HARDWARE,
    .usage = "audio [report | mute on|off | apps | forget SUBJECT | deny SUBJECT | stop PID]",
    .about = "The microphone: its state, the hardware report, the mute switch and the\n"
             "programs allowed to record.",
    .options = COMMAND_JSON,
};

static const char *access_word(uint32_t access)
{
    switch (access) {
    case AUDIO_MIC_ACCESS_ALLOWED:   return "allowed";
    case AUDIO_MIC_ACCESS_DENIED:    return "denied";
    case AUDIO_MIC_ACCESS_NOT_ASKED: return "not asked";
    case AUDIO_MIC_ACCESS_ASKING:    return "asking";
    case AUDIO_MIC_ACCESS_QUIET:     return "quiet";
    case AUDIO_MIC_ACCESS_REFUSED:   return "refused";
    default:                         return "?";
    }
}

static void say_error(long err, const char *what)
{
    if (err == -EPERM)
        command_error(&c, (int)err, "%s: not allowed for this account", what);
    else if (err == -EACCES)
        command_error(&c, (int)err, "%s: an agent may not use the microphone", what);
    else
        command_error(&c, (int)err, "%s: %s", what, error_name((int)err));
}

static int show_state(void)
{
    struct audio_mic_info info;
    int err = audio_mic_info(&info);
    if (err < 0) {
        say_error(err, "can't read the microphone's state");
        return command_end(&c);
    }
    struct audio_capture_entry who[AUDIO_CAPTURE_LIST_MAX];
    long n = audio_capture_list(who, AUDIO_CAPTURE_LIST_MAX);
    if (n < 0) {
        say_error(n, "can't list the recordings");
        return command_end(&c);
    }
    size_t shown = (size_t)n < AUDIO_CAPTURE_LIST_MAX ? (size_t)n : AUDIO_CAPTURE_LIST_MAX;
    bool present = (info.flags & AUDIO_MIC_PRESENT) != 0;
    if (c.json) {
        json_bool(&c, "present", present);
        json_string(&c, "source", info.source);
        json_bool(&c, "muted", (info.flags & AUDIO_MIC_MUTED) != 0);
        json_bool(&c, "jack", (info.flags & AUDIO_MIC_JACK) != 0);
        json_bool(&c, "broken", (info.flags & AUDIO_MIC_BROKEN) != 0);
        json_uint(&c, "streams", info.streams);
        json_uint(&c, "opened_since_boot", info.opened);
        json_array(&c, "recording");
        for (size_t i = 0; i < shown; i++) {
            json_object(&c, NULL);
            json_int(&c, "pid", who[i].pid);
            json_uint(&c, "uid", who[i].uid);
            json_string(&c, "name", who[i].name);
            json_string(&c, "subject", who[i].subject);
            json_uint(&c, "streams", who[i].streams);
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
        command_print(&c, "Microphone: none (no sound device can record; 'sudo audio report' "
                          "says why)\n");
        return command_end(&c);
    }
    command_print(&c, "Microphone: %s%s%s\n", info.source,
                  (info.flags & AUDIO_MIC_MUTED) ? ", muted" : "",
                  (info.flags & AUDIO_MIC_BROKEN) ? ", failed until the next boot" : "");
    if (shown == 0)
        command_print(&c, "  Nobody records now.\n");
    for (size_t i = 0; i < shown; i++)
        command_print(&c, "  %s: %s (pid %ld, %s, uid %u)\n",
                      who[i].streams > 0 ? "Recording" : "Ended just now", who[i].name,
                      (long)who[i].pid, who[i].subject, who[i].uid);
    return command_end(&c);
}

static int show_report(void)
{
    char *text = malloc(AUDIO_REPORT_MAX);
    if (text == NULL) {
        command_error(&c, -ENOMEM, "out of memory");
        return command_end(&c);
    }
    long n = audio_report(text, AUDIO_REPORT_MAX);
    if (n == -EPERM)
        command_error(&c, (int)n, "only root may read the report ('sudo audio report')");
    else if (n == -EACCES)
        command_error(&c, (int)n, "an agent may not read the sound hardware's report");
    else if (n < 0 && n != -ERANGE)
        say_error(n, "no report");
    else if (c.json) {
        json_string(&c, "report", text);
        json_bool(&c, "cut", n == -ERANGE);
    } else {
        command_write(&c, text, strlen(text));
        if (n == -ERANGE)
            command_print(&c, "(cut: longer than %u bytes)\n", AUDIO_REPORT_MAX);
    }
    free(text);
    return command_end(&c);
}

static int show_apps(void)
{
    static struct audio_mic_app apps[AUDIO_MIC_APPS_MAX];
    long n = audio_mic_apps(apps, AUDIO_MIC_APPS_MAX);
    if (n < 0) {
        say_error(n, "can't list the programs");
        return command_end(&c);
    }
    size_t shown = (size_t)n < AUDIO_MIC_APPS_MAX ? (size_t)n : AUDIO_MIC_APPS_MAX;
    if (c.json) {
        json_array(&c, "apps");
        for (size_t i = 0; i < shown; i++) {
            json_object(&c, NULL);
            json_string(&c, "subject", apps[i].subject);
            json_uint(&c, "uid", apps[i].uid);
            json_bool(&c, "allowed", (apps[i].flags & AUDIO_MIC_APP_ALLOWED) != 0);
            json_bool(&c, "in_use", (apps[i].flags & AUDIO_MIC_APP_IN_USE) != 0);
            json_end_object(&c);
        }
        json_end_array(&c);
        return command_end(&c);
    }
    if (shown == 0)
        command_print(&c, "No program has asked for the microphone.\n");
    for (size_t i = 0; i < shown; i++)
        command_print(&c, "%-8s %s (uid %u)%s\n",
                      (apps[i].flags & AUDIO_MIC_APP_ALLOWED) ? "allowed" : "denied",
                      apps[i].subject, apps[i].uid,
                      (apps[i].flags & AUDIO_MIC_APP_IN_USE) ? ", recording now" : "");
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
    err = audio_mic_set(subject, deny, me.uid);
    if (err == -ENOENT)
        command_error(&c, err, "%s was never asked for the microphone", subject);
    else if (err == -EINVAL)
        command_error(&c, err, "'%s' is not a program's name here (app:NAME, bin:NAME or "
                               "path:/PATH)", subject);
    else if (err == -EPERM)
        command_error(&c, err, "only the person can %s, in Settings > Privacy > Microphone",
                      deny ? "deny another program" : "forget an answer");
    else if (err < 0)
        say_error(err, deny ? "can't deny it" : "can't forget it");
    else if (!c.json)
        command_print(&c, deny ? "%s may not record any more.\n"
                               : "%s will be asked again next time.\n", subject);
    return command_end(&c);
}

/* ----------------------------------------------------------- selftest -- */

static int selftest(void)
{
    int failures = 0;
    static char out[COMMAND_OUT_SIZE];
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    const char *plain[] = { "audio" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Microphone:"), "the state");
    const char *json[] = { "audio", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"present\":") &&
                            command_contains(out, "\"rule\":\""), "--json");
    const char *report[] = { "audio", "report" };
    int r = command_run_capture(report, 2, out, sizeof out);
    COMMAND_CHECK(failures, root ? r == 0 && command_contains(out, "Verdict:")
                                 : r == 1 && command_contains(out, "only root"),
                  "the report (root), or refused");
    const char *apps[] = { "audio", "apps" };
    COMMAND_CHECK(failures, command_run_capture(apps, 2, out, sizeof out) == 0, "apps");
    const char *bad_subject[] = { "audio", "deny", "no such thing" };
    COMMAND_CHECK(failures, command_run_capture(bad_subject, 3, out, sizeof out) == 1 &&
                            command_contains(out, "not a program's name"), "a bad subject");
    /* The person's own: a command is refused, and told where to go. */
    const char *forget[] = { "audio", "forget", "app:never-asked-here" };
    COMMAND_CHECK(failures, command_run_capture(forget, 3, out, sizeof out) == 1 &&
                            command_contains(out, "Settings > Privacy > Microphone"),
                  "forget: the person's own");
    const char *on[] = { "audio", "mute", "off" };
    COMMAND_CHECK(failures, command_run_capture(on, 3, out, sizeof out) == 1 &&
                            command_contains(out, "Settings > Privacy > Microphone"),
                  "un-mute: the person's own");
    const char *bad[] = { "audio", "mute", "maybe" };
    COMMAND_CHECK(failures, command_run_capture(bad, 3, out, sizeof out) == 2, "usage");
    const char *pid[] = { "audio", "stop", "x1" };
    COMMAND_CHECK(failures, command_run_capture(pid, 3, out, sizeof out) == 2, "stop needs a pid");
    printf("audio selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
    if ((strcmp(word, "forget") == 0 || strcmp(word, "deny") == 0) && argc == 3)
        return set_subject(argv[2], strcmp(word, "deny") == 0);
    if (strcmp(word, "mute") == 0 && argc == 3 &&
        (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "off") == 0)) {
        int err = audio_mic_mute(strcmp(argv[2], "on") == 0);
        if (err == -EPERM)
            command_error(&c, err, "only the person can turn the microphone back on, in "
                                   "Settings > Privacy > Microphone");
        else if (err < 0)
            say_error(err, "can't switch the microphone");
        else if (!c.json)
            command_print(&c, "Microphone %s.\n", strcmp(argv[2], "on") == 0 ? "muted"
                                                                             : "on");
        return command_end(&c);
    }
    if (strcmp(word, "stop") == 0 && argc == 3) {
        long pid = 0;
        const char *d = argv[2];
        for (; *d >= '0' && *d <= '9' && pid < 1000000000L; d++)
            pid = pid * 10 + (*d - '0');
        if (*argv[2] == '\0' || *d != '\0' || pid <= 0)
            return command_usage(&c, "stop needs a process number");
        int err = audio_capture_stop(pid);
        if (err == -ESRCH)
            command_error(&c, err, "pid %ld is not recording", pid);
        else if (err < 0)
            say_error(err, "can't stop it");
        else if (!c.json)
            command_print(&c, "Stopped pid %ld's recording.\n", pid);
        return command_end(&c);
    }
    return command_usage(&c, "no such part");
}

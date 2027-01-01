/*
 * service - the system services: what runs, how it is doing, and (as
 * root) starting, stopping and restarting one.
 *
 *   service                    the same as `service list`
 *   service list               every service: state, restarts, notes
 *   service status NAME        one service in detail
 *   service start NAME         start it (a failed one starts afresh)
 *   service stop NAME          stop it; it stays stopped
 *   service restart NAME       stop it and start it again
 *   service enable NAME        start it at boot again (root)
 *   service disable NAME       do not start it at boot (root; never a service
 *                              the system needs), from the next boot on
 *   service log NAME           its last lines (root): what initk logged
 *                              about it and what its processes logged
 *   service help               this text
 *
 * It asks initk, process 1, over its port "init" (docs/SERVICES.md
 * section 6, init_client.h); initk decides who may do what: anyone may
 * look, only root may change a service or read its lines. Exit code 0 when done (also when
 * there was nothing to do: starting a running service), 1 when initk
 * refused or could not be asked, 2 for a command line that is wrong.
 *
 * `service --json` (list) and `service --json status NAME` give the same
 * answers as one JSON object (K1790; the keys: docs/JSON_OUTPUT.md): the
 * very fields the text shows, from the same questions to initk, so never
 * more than initk lets this caller see. The forms that change a service,
 * and `log`, refuse --json.
 */
#include "command.h"
#include "init_client.h"

static struct command c = {
    .name = "service",
    .usage = "service [list] | status NAME | start|stop|restart NAME | enable|disable NAME | "
             "log NAME | help",
    .about = "The system services: every one's state (list), one in detail (status);\n"
             "as root, start, stop, restart, enable or disable at boot, and read its\n"
             "last lines (log). --json is for list and status.",
    .options = COMMAND_JSON,
};

#define EXIT_OK      0
#define EXIT_FAILED  1
#define EXIT_USAGE   2

static void usage(void)
{
    printf("usage: service [list]              every service and its state\n"
           "       service status NAME         one service in detail\n"
           "       service start NAME          start it (root)\n"
           "       service stop NAME           stop it (root)\n"
           "       service restart NAME        stop it and start it again (root)\n"
           "       service enable NAME         start it at boot (root)\n"
           "       service disable NAME        do not start it at boot (root)\n"
           "       service log NAME            its last lines (root)\n"
           "       service help                this text\n");
}

/* The words for an error of the request itself (not initk's answer). */
static int cannot_ask(int err)
{
    if (err == -ENOENT)
        printf("service: initk is not running (no process 1)\n");
    else if (err == -ETIMEDOUT)
        printf("service: initk did not answer\n");
    else if (err == -EPROTO)
        printf("service: initk's answer made no sense\n");
    else
        printf("service: can't ask initk: %s\n", error_name(err));
    return EXIT_FAILED;
}

/* ---------------------------------------------------------------- list -- */

static int list(void)
{
    size_t total = 0;
    int err = init_client_list(NULL, 0, &total);
    if (err < 0)
        return cannot_ask(err);
    if (total == 0) {
        printf("initk has no services.\n");
        return EXIT_OK;
    }
    /* Room for a few more, should the count grow while we read. */
    size_t room = total + 8;
    struct init_service_brief *services = calloc(room, sizeof *services);
    if (services == NULL) {
        printf("service: out of memory\n");
        return EXIT_FAILED;
    }
    int n = init_client_list(services, room, &total);
    if (n < 0) {
        free(services);
        return cannot_ask(n);
    }
    int name_w = 4, state_w = 5;                    /* "NAME", "STATE" */
    for (int i = 0; i < n; i++) {
        int w = (int)strlen(services[i].name);
        if (w > name_w)
            name_w = w;
        w = (int)strlen(init_state_text(services[i].state));
        if (w > state_w)
            state_w = w;
    }
    printf("%-*s  %-*s  %8s  %-8s  %s\n", name_w, "NAME", state_w, "STATE", "RESTARTS", "AT BOOT",
           "NOTES");
    unsigned ready = 0, failed = 0;
    for (int i = 0; i < n; i++) {
        const struct init_service_brief *s = &services[i];
        char notes[96];
        init_flags_text(s->flags, notes, sizeof notes);
        printf("%-*s  %-*s  %8u  %-8s  %s\n", name_w, s->name, state_w,
               init_state_text(s->state), s->restarts, init_boot_text(s->boot), notes);
        ready += s->state == INIT_STATE_READY;
        failed += s->state == INIT_STATE_FAILED;
    }
    printf("%d service%s: %u ready, %u failed", n, n == 1 ? "" : "s", ready, failed);
    if ((size_t)n < total)
        printf(" (initk has %zu; %zu not shown)", total, total - (size_t)n);
    printf("\n");
    free(services);
    return EXIT_OK;
}

/* -------------------------------------------------------------- status -- */

static int status(const char *name)
{
    struct init_service_status st;
    int err = init_client_status(name, &st);
    if (err == -ENOENT && init_client_up()) {
        printf("service: no service called %s\n", name);
        return EXIT_FAILED;
    }
    if (err < 0)
        return cannot_ask(err);
    char since[48], last[64], notes[96];
    init_since_text(st.since_ms, since, sizeof since);
    init_last_exit_text(&st, last, sizeof last);
    init_flags_text(st.flags, notes, sizeof notes);
    if (st.description[0] != '\0')
        printf("%s - %s\n", st.name, st.description);
    else
        printf("%s\n", st.name);
    printf("  State:       %s, since %s\n", init_state_text(st.state), since);
    if (st.why[0] != '\0')
        printf("  Why:         %s\n", st.why);
    if (st.pid > 0)
        printf("  Process:     pid %ld\n", (long)st.pid);
    else
        printf("  Process:     none\n");
    if (st.user[0] != '\0')
        printf("  Runs as:     %s\n", st.user);
    printf("  Restarts:    %u\n", st.restarts);
    printf("  Last exit:   %s\n", last);
    printf("  Should run:  %s\n", (st.flags & INIT_SERVICE_WANTED) ? "yes" : "no");
    printf("  At boot:     %s\n", st.boot == INIT_BOOT_REQUIRED ? "required (the system needs it)"
                                : st.boot == INIT_BOOT_DISABLED ? "disabled (by root)"
                                : init_boot_text(st.boot));
    if (init_boot_list_text(st.boot_list) != NULL)
        printf("               %s\n", init_boot_list_text(st.boot_list));
    if (notes[0] != '\0')
        printf("  Notes:       %s\n", notes);
    return EXIT_OK;
}

/* ------------------------------------------------- start, stop, restart -- */

static int control(uint32_t op, const char *verb, const char *name)
{
    int err = init_client_control(op, name);
    struct init_service_status st;
    if (err == 0) {
        /* initk has begun; say where it got to. */
        if (init_client_status(name, &st) == 0)
            printf("service: asked initk to %s %s; it is %s now\n", verb, name,
                   init_state_text(st.state));
        else
            printf("service: asked initk to %s %s\n", verb, name);
        return EXIT_OK;
    }
    switch (err) {
    case -EPERM:
        if (op != INIT_MSG_START && init_client_status(name, &st) == 0 &&
            (st.flags & INIT_SERVICE_PROTECTED)) {
            printf("service: %s is protected: nobody may %s it, root included; only a "
                   "shutdown stops it", name, verb);
            /* securityk can be left off at boot (the kernel then writes the
             * store itself); the account service can't: without it no
             * password is checked. */
            if (!(st.flags & INIT_SERVICE_ACCOUNTS))
                printf(" (or boot with %s=off)", name);
            printf("\n");
        } else {
            printf("service: only root may %s a service (try 'sudo service %s %s')\n", verb,
                   verb, name);
        }
        return EXIT_FAILED;
    case -ENOENT:
        if (!init_client_up())
            return cannot_ask(err);
        printf("service: no service called %s\n", name);
        return EXIT_FAILED;
    case -EALREADY:
        printf("service: %s is already %s; nothing to do\n", name,
               op == INIT_MSG_STOP ? "stopped" : "running");
        return EXIT_OK;
    case -EBUSY:
        printf("service: the system is shutting down\n");
        return EXIT_FAILED;
    case -EINVAL:
        /* initk refuses to change a service left out of this boot. */
        if (init_client_status(name, &st) == 0 && (st.flags & INIT_SERVICE_LEFT_OUT)) {
            printf("service: %s is left out of this boot%s%s%s\n", name,
                   st.why[0] != '\0' ? " (" : "", st.why, st.why[0] != '\0' ? ")" : "");
            return EXIT_FAILED;
        }
        printf("service: initk refused to %s %s: %s\n", verb, name, error_name(err));
        return EXIT_FAILED;
    default:
        return cannot_ask(err);
    }
}

/* ---------------------------------------------------- enable, disable -- */

/* Whether it starts at boot (K148): root's list, from the next boot on. */
static int boot_control(bool on, const char *name)
{
    const char *verb = on ? "enable" : "disable";
    int err = init_client_control(on ? INIT_MSG_ENABLE : INIT_MSG_DISABLE, name);
    struct init_service_status st;
    switch (err) {
    case 0:
        printf("service: %s %s at boot from the next boot on", name,
               on ? "starts" : "does not start");
        if (init_client_status(name, &st) == 0 && !on &&
            (st.state == INIT_STATE_READY || st.state == INIT_STATE_STARTING))
            printf(" (it keeps running now: 'service stop %s' stops it)", name);
        else if (init_client_status(name, &st) == 0 && on && (st.flags & INIT_SERVICE_LEFT_OUT))
            printf(" (it is left out of this boot)");
        printf("\n");
        /* Whether it lasts: said plainly, never left to be found out. */
        if (init_client_status(name, &st) == 0 && init_boot_list_text(st.boot_list) != NULL)
            printf("service: %s\n", init_boot_list_text(st.boot_list));
        return EXIT_OK;
    case -EBUSY:
        printf("service: root's list of services turned off at boot is being saved by another "
               "program; nothing was changed - try again\n");
        return EXIT_FAILED;
    case -EPERM:
        if (!on && init_client_status(name, &st) == 0 && st.boot == INIT_BOOT_REQUIRED)
            printf("service: %s can't be disabled: the system needs it (a critical, protected "
                   "or login service, or one of those needs it)\n", name);
        else
            printf("service: only root may %s a service (try 'sudo service %s %s')\n", verb,
                   verb, name);
        return EXIT_FAILED;
    case -ENOENT:
        if (!init_client_up())
            return cannot_ask(err);
        if (init_client_status(name, &st) == 0)
            break;                      /* it is there: the list's folder is not */
        printf("service: no service called %s\n", name);
        return EXIT_FAILED;
    case -ETIMEDOUT:
    case -EPROTO:
        return cannot_ask(err);
    default:
        break;
    }
    printf("service: root's list of services turned off at boot could not be written: %s\n",
           error_name(err));
    return EXIT_FAILED;
}

/* ----------------------------------------------------------------- log -- */

static int show_log(const char *name)
{
    static struct init_log_line lines[INIT_LOG_KEPT];
    int n = init_client_log(name, lines, INIT_LOG_KEPT);
    if (n == -EPERM) {
        printf("service: only root may read a service's lines (try 'sudo service log %s')\n",
               name);
        return EXIT_FAILED;
    }
    if (n == -ENOENT && init_client_up()) {
        printf("service: no service called %s\n", name);
        return EXIT_FAILED;
    }
    if (n < 0)
        return cannot_ask(n);
    if (n == 0) {
        printf("%s has no lines yet.\n", name);
        return EXIT_OK;
    }
    static const char *const tags[] = { "  INFO", "    OK", "  WARN", "FAILED" };
    for (int i = 0; i < n; i++) {
        const struct init_log_line *l = &lines[i];
        printf("[%5lu.%03lu] %s %s\n", (unsigned long)(l->time_ms / 1000),
               (unsigned long)(l->time_ms % 1000), l->level < 4 ? tags[l->level] : "     ?",
               l->text);
    }
    return EXIT_OK;
}

/* ------------------------------------------------ --json (K1790) -- */

/* initk's words for a state or a boot setting, as one snake_case word. */
static const char *state_key(uint8_t state)
{
    switch (state) {
    case INIT_STATE_STOPPED:  return "stopped";
    case INIT_STATE_STARTING: return "starting";
    case INIT_STATE_READY:    return "ready";
    case INIT_STATE_STOPPING: return "stopping";
    case INIT_STATE_WAITING:  return "waiting_to_restart";
    case INIT_STATE_FAILED:   return "failed";
    default:                  return "unknown";
    }
}

/* A name from initk: outside data, read only up to its field's size. */
static void json_field(const char *key, const char *text, size_t size)
{
    json_string_n(&c, key, text, strnlen(text, size));
}

/* The notes the text's NOTES column shows (init_flags_text), one key each. */
static void json_notes(uint8_t flags)
{
    json_bool(&c, "critical", (flags & INIT_SERVICE_CRITICAL) != 0);
    json_bool(&c, "protected", (flags & INIT_SERVICE_PROTECTED) != 0);
    json_bool(&c, "session", (flags & INIT_SERVICE_SESSION) != 0);
    json_bool(&c, "network_service", (flags & INIT_SERVICE_NET) != 0);
    json_bool(&c, "account_service", (flags & INIT_SERVICE_ACCOUNTS) != 0);
    json_bool(&c, "left_out", (flags & INIT_SERVICE_LEFT_OUT) != 0);
}

/* cannot_ask's words, into the JSON's errors (and standard error). */
static int json_cannot_ask(int err)
{
    if (err == -ENOENT)
        command_error(&c, err, "initk is not running (no process 1)");
    else if (err == -ETIMEDOUT)
        command_error(&c, err, "initk did not answer");
    else if (err == -EPROTO)
        command_error(&c, err, "initk's answer made no sense");
    else
        command_error(&c, err, "can't ask initk: %s", error_name(err));
    return command_end(&c);
}

static int json_list(void)
{
    size_t total = 0;
    int err = init_client_list(NULL, 0, &total);
    if (err < 0)
        return json_cannot_ask(err);
    size_t room = total + 8;                /* as list(): a few more may come */
    struct init_service_brief *services = calloc(room, sizeof *services);
    if (services == NULL) {
        command_error(&c, -ENOMEM, "out of memory");
        return command_end(&c);
    }
    int n = init_client_list(services, room, &total);
    if (n < 0) {
        free(services);
        return json_cannot_ask(n);
    }
    unsigned ready = 0, failed = 0;
    json_array(&c, "services");
    for (int i = 0; i < n; i++) {
        const struct init_service_brief *s = &services[i];
        json_object(&c, NULL);
        json_field("name", s->name, sizeof s->name);
        json_string(&c, "state", state_key(s->state));
        json_uint(&c, "restarts", s->restarts);
        json_string(&c, "at_boot", init_boot_text(s->boot));
        json_notes(s->flags);
        json_end_object(&c);
        ready += s->state == INIT_STATE_READY;
        failed += s->state == INIT_STATE_FAILED;
    }
    json_end_array(&c);
    json_uint(&c, "ready", ready);
    json_uint(&c, "failed", failed);
    json_uint(&c, "total", total);
    json_bool(&c, "cut", (size_t)n < total);
    free(services);
    return command_end(&c);
}

static int json_status(const char *name)
{
    struct init_service_status st;
    int err = init_client_status(name, &st);
    if (err == -ENOENT && init_client_up()) {
        command_error(&c, err, "no service called %s", name);
        return command_end(&c);
    }
    if (err < 0)
        return json_cannot_ask(err);
    json_object(&c, "service");
    json_field("name", st.name, sizeof st.name);
    json_field("description", st.description, sizeof st.description);
    json_string(&c, "state", state_key(st.state));
    json_uint(&c, "since_ms", st.since_ms);
    json_field("why", st.why, sizeof st.why);
    if (st.pid > 0)
        json_int(&c, "pid", st.pid);
    else
        json_null(&c, "pid");
    if (st.user[0] != '\0')
        json_field("user", st.user, sizeof st.user);
    else
        json_null(&c, "user");
    json_uint(&c, "restarts", st.restarts);
    char last[64];
    init_last_exit_text(&st, last, sizeof last);
    if (st.flags & INIT_SERVICE_EXITED) {
        json_int(&c, "last_exit_status", st.last_exit);
        json_string(&c, "last_exit", last);
    } else {
        json_null(&c, "last_exit_status");
        json_null(&c, "last_exit");
    }
    json_bool(&c, "should_run", (st.flags & INIT_SERVICE_WANTED) != 0);
    json_string(&c, "at_boot", init_boot_text(st.boot));
    const char *lasting = init_boot_list_text(st.boot_list);
    if (lasting != NULL)
        json_string(&c, "at_boot_note", lasting);
    else
        json_null(&c, "at_boot_note");
    json_notes(st.flags);
    json_end_object(&c);
    return command_end(&c);
}

static int selftest(void)
{
    int failures = 0;
    static char out[16384];
    /* With initk (a real boot) the list; without it (the test kernel)
     * "initk is not running" - whole JSON and exit 1 either way. */
    const char *json[] = { "service", "--json" };
    int r = command_run_capture(json, 2, out, sizeof out);
    COMMAND_CHECK(failures, (r == 0 && command_contains(out, "\"services\":[") &&
                             command_contains(out, "\"ok\":true}")) ||
                            (r == 1 && command_contains(out, "initk is not running") &&
                             command_contains(out, "\"ok\":false}")),
                  "--json");
    /* Standard error is captured with it, so the strict read is for a run
     * without an error line; the kernel test reads the two apart. */
    COMMAND_CHECK(failures, r != 0 || command_json_whole(out), "whole JSON");
    const char *change[] = { "service", "--json", "stop", "netk" };
    COMMAND_CHECK(failures, command_run_capture(change, 4, out, sizeof out) == 2 &&
                            !command_contains(out, "{\"command\""),
                  "--json on a change: refused, exit 2, no half object");
    const char *bad[] = { "service", "--json", "status", "../netk" };
    COMMAND_CHECK(failures, command_run_capture(bad, 4, out, sizeof out) == 2,
                  "a wrong name: exit 2");
    printf("service selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

/* ---------------------------------------------------------------- main -- */

/* The NAME argument: checked here, so a wrong one is a usage error even
 * when initk is not there to say so. */
static bool name_ok(const char *name)
{
    if (init_service_name_valid(name))
        return true;
    printf("service: '%s' is not a service name (1 to %d letters, digits, '-' and '_')\n",
           name, INIT_SERVICE_NAME_SIZE - 1);
    return false;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (c.json) {
        if (argc == 1 || (argc == 2 && strcmp(argv[1], "list") == 0))
            return json_list();
        if (argc == 3 && strcmp(argv[1], "status") == 0) {
            if (!init_service_name_valid(argv[2]))
                return command_usage(&c, "'%s' is not a service name (1 to %d letters, "
                                         "digits, '-' and '_')", argv[2],
                                     INIT_SERVICE_NAME_SIZE - 1);
            return json_status(argv[2]);
        }
        return command_usage(&c, "--json is for list and status NAME");
    }
    if (argc == 1 || (argc == 2 && strcmp(argv[1], "list") == 0))
        return list();
    const char *command = argv[1];
    if (argc == 2 && (strcmp(command, "help") == 0 || strcmp(command, "--help") == 0 ||
                      strcmp(command, "-h") == 0)) {
        usage();
        return EXIT_OK;
    }
    static const struct { const char *word; uint32_t op; } controls[] = {
        { "start", INIT_MSG_START }, { "stop", INIT_MSG_STOP }, { "restart", INIT_MSG_RESTART },
    };
    if (argc == 3 && strcmp(command, "status") == 0)
        return name_ok(argv[2]) ? status(argv[2]) : EXIT_USAGE;
    if (argc == 3 && (strcmp(command, "enable") == 0 || strcmp(command, "disable") == 0))
        return name_ok(argv[2]) ? boot_control(command[0] == 'e', argv[2]) : EXIT_USAGE;
    if (argc == 3 && strcmp(command, "log") == 0)
        return name_ok(argv[2]) ? show_log(argv[2]) : EXIT_USAGE;
    for (size_t i = 0; argc == 3 && i < sizeof controls / sizeof controls[0]; i++)
        if (strcmp(command, controls[i].word) == 0)
            return name_ok(argv[2]) ? control(controls[i].op, controls[i].word, argv[2])
                                    : EXIT_USAGE;
    usage();
    return EXIT_USAGE;
}

/*
 * sudo - run one program as root, after root's password (G8d stage 4:
 * the kernel shell's `sudo`, as a program; abi/process.h's
 * PROCESS_SPAWN_AS).
 *
 * The kernel decides everything that matters: the password is checked as
 * at the login screen (the same waits after wrong ones), the built-in
 * password opens nothing, an agent is never allowed, and only a command
 * typed in the window in front (or at the console) may ask - a window in
 * the background is refused. Every start and every refusal is in the security log ("run
 * as"). The program gets root's own environment, not this one's.
 *
 * sudo's own options come before the program's name; everything after it
 * is the program's, --json included.
 */
#include "command.h"
#include "security/shell_names.h"

static struct command c = {
    .name = "sudo",
    .group = HELP_GROUP_USERS,
    .usage = "sudo PROGRAM [ARGUMENT...]",
    .about = "Runs PROGRAM as root after root's password. kosh's own commands (cd, exit, "
             "...) and su are not programs sudo can run.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

/* Running something as root needs a password typed at the keyboard; the
 * kernel test that does it is src/session/run_as_test.c. Here: what can
 * be checked without one. */
static int selftest(void)
{
    int failures = 0;
    char out[1024];
    const char *preview[] = { "sudo", "--preview", "--json", "ls", "-l" };
    COMMAND_CHECK(failures, command_run_capture(preview, 5, out, sizeof out) == 0 &&
                            command_contains(out, "\"would\":\"run as root\"") &&
                            command_contains(out, "\"program\":\"ls\""),
                  "--preview");
    const char *none[] = { "sudo" };
    COMMAND_CHECK(failures, command_run_capture(none, 1, out, sizeof out) == 2, "no program");
    const char *builtin[] = { "sudo", "exit" };
    COMMAND_CHECK(failures, command_run_capture(builtin, 2, out, sizeof out) == 2 &&
                            command_contains(out, "kosh"),
                  "a kosh command refused");
    const char *nested[] = { "sudo", "su" };
    COMMAND_CHECK(failures, command_run_capture(nested, 2, out, sizeof out) == 2, "sudo su");
    /* Every name kosh keeps for itself gets "not a program" (exit 2), from
     * the shared list (audit 16, L5). */
    static const char *const reserved[] = { KOSH_BUILTIN_NAMES, KOSH_WORD_NAMES };
    for (size_t i = 0; i < sizeof reserved / sizeof reserved[0]; i++) {
        /* --preview: even a sudo without this check would only say what
         * it would do, never ask for a password here. */
        const char *word[] = { "sudo", "--preview", reserved[i] };
        COMMAND_CHECK(failures, command_run_capture(word, 3, out, sizeof out) == 2 &&
                                command_contains(out, "not a program"), "a kosh name");
    }
    /* Nothing that would ask for a password (a captured child still
     * reads the console): the prompt is tested through a terminal by
     * src/session/run_as_test.c. */
    printf("sudo selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

/* kosh's own commands: not programs (they change kosh itself). From the
 * list kosh and the installer share (security/shell_names.h), so sudo
 * can't drift from them (audit 16, L5: its own copy didn't know kosh's
 * words for other programs). */
static bool kosh_command(const char *name)
{
    static const char *const words[] = { KOSH_BUILTIN_NAMES };
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++)
        if (strcmp(name, words[i]) == 0)
            return true;
    return false;
}

/* kosh's words that stand for another program's command (`install X` is
 * `kondensar install X`): no program of that name exists in /bin. */
static bool kosh_word(const char *name)
{
    return !kosh_command(name) && shell_name_reserved(name);
}

int main(int argc, char **argv)
{
    /* Only the options before the program's name are sudo's. */
    int own = 1;
    while (own < argc && strncmp(argv[own], "--", 2) == 0 && strcmp(argv[own], "--") != 0)
        own++;
    int rest = own < argc && strcmp(argv[own], "--") == 0 ? own + 1 : own;
    if (own > 7)
        return command_usage(&c, "too many options");
    char *mine[8];
    int mine_count = own;
    for (int i = 0; i < mine_count; i++)
        mine[i] = argv[i];
    mine[mine_count] = NULL;
    int r = command_begin(&c, &mine_count, mine);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (rest >= argc)
        return command_usage(&c, "which program? (sudo PROGRAM [ARGUMENT...])");
    const char *program = argv[rest];
    if (kosh_command(program))
        return command_usage(&c, "'%s' is part of kosh, not a program; sudo starts programs",
                             program);
    if (kosh_word(program))
        return command_usage(&c, "'%s' is kosh's word for another program's command, not a "
                             "program; sudo starts programs: run that program with sudo "
                             "(kosh's 'help' names it)", program);
    if (strcmp(program, "su") == 0 || strcmp(program, "sudo") == 0)
        return command_usage(&c, "sudo doesn't start %s; 'su' alone starts a shell as root",
                             program);
    if (c.json && !c.preview)
        return command_usage(&c, "--json goes after the program's name, for the program "
                                 "(sudo's own --json is for --preview)");
    if (c.preview) {
        if (c.json) {
            json_string(&c, "would", "run as root");
            json_string(&c, "program", program);
            json_array(&c, "arguments");
            for (int i = rest + 1; i < argc; i++)
                json_string(&c, NULL, argv[i]);
            json_end_array(&c);
        } else {
            command_print(&c, "Would ask for root's password and run as root:");
            for (int i = rest; i < argc; i++)
                command_print(&c, " %s", argv[i]);
            command_print(&c, "\n");
        }
        return command_end(&c);
    }
    command_flush(&c);
    int code = command_run_as(&c, "root", (const char *const *)argv + rest,
                              (size_t)(argc - rest));
    command_end(&c);
    return code;
}

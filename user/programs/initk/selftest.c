/*
 * selftest.c - `initk --selftest`: the service file rules, the graph and
 * the state machine, on service files written in memory and on a time
 * that the test moves by itself (src/proc/initk_app_test.c runs it).
 *
 * The checks of "does /bin/<program> exist" and "does the account
 * exist" are answered here (fake_checks): a program whose name starts
 * with "missing" is not there, and the accounts are root and user. One
 * test also reads a real folder made in /tmp, for initk_load_dir.
 */
#include "initk.h"
#include "settings.h"           /* SETTINGS_FILE_MAX */
#include "abi/init.h"           /* INIT_BOOT_LIST_* */

static int checks, failed;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failed++;                 \
        printf("  FAILED line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } \
    } while (0)

/* ------------------------------------------------------------ helpers -- */

static bool fake_program(void *context, const char *program)
{
    (void)context;
    return strncmp(program, "missing", 7) != 0;
}

static bool fake_user(void *context, const char *user)
{
    (void)context;
    return strcmp(user, "root") == 0 || strcmp(user, "user") == 0;
}

static const struct initk_checks fake_checks = {
    .program_exists = fake_program, .user_exists = fake_user, .context = NULL,
};

static struct initk_registry reg;

static void fresh(void)
{
    initk_registry_init(&reg, &fake_checks);
}

static int add(const char *file, const char *text)
{
    return initk_add_service_text(&reg, file, text, strlen(text));
}

/* A file with `program = "p"` and the given lines after it. */
static int add_with(const char *name, const char *lines)
{
    static char text[2048], file[64];
    snprintf(text, sizeof text, "[service]\nprogram = \"p\"\n%s", lines);
    snprintf(file, sizeof file, "%s.conf", name);
    return add(file, text);
}

static struct initk_service *svc(const char *name)
{
    int i = initk_find(&reg, name);
    return i < 0 ? NULL : &reg.services[i];
}

#define ANY_LINE 0xFFFFFFFFu

/* Is there a problem in `file` (NULL: any), on `line` (ANY_LINE: any),
 * whose message contains `fragment`? */
static bool problem(const char *file, unsigned line, const char *fragment)
{
    for (size_t k = 0; k < reg.problem_count; k++) {
        const struct initk_problem *p = &reg.problems[k];
        if ((file == NULL || strcmp(p->file, file) == 0) &&
            (line == ANY_LINE || p->line == line) && strstr(p->message, fragment) != NULL)
            return true;
    }
    return false;
}

static void show_problems(void)
{
    for (size_t k = 0; k < reg.problem_count; k++)
        printf("    (%s:%u %s)\n", reg.problems[k].file, reg.problems[k].line,
               reg.problems[k].message);
}

/* Read one file alone; is it refused with a problem on `line` that
 * contains `fragment`? */
static bool refused(const char *text, unsigned line, const char *fragment)
{
    fresh();
    int err = add("t.conf", text);
    bool ok = err == -EINVAL && svc("t") != NULL && svc("t")->exclusion == INITK_REFUSED &&
              problem("t.conf", line, fragment);
    if (!ok) {
        printf("  (refused? err %d, wanted line %u '%s')\n", err, line, fragment);
        show_problems();
    }
    return ok;
}

/* Read one file alone: accepted with no problem at all? */
static bool accepted(const char *text)
{
    fresh();
    int err = add("t.conf", text);
    bool ok = err == 0 && reg.problem_count == 0;
    if (!ok) {
        printf("  (accepted? err %d)\n", err);
        show_problems();
    }
    return ok;
}

/* ------------------------------------------------------------ parsing -- */

static void test_full_file(void)
{
    static const char text[] =
        "# securityk.conf - the protected security service (S4).\n"
        "[service]\n"
        "description    = \"The only writer of the security store and log\"\n"
        "program        = \"securityk\"        # in /bin\n"
        "arguments      = [\"--quiet\", \"two words\"]\n"
        "user           = \"root\"\n"
        "needs          = []\n"
        "after          = []\n"
        "critical       = true\n"
        "restart        = \"always\"\n"
        "restart_limit  = 3\n"
        "restart_window = 60\n"
        "ready          = \"notify\"\n"
        "start_timeout  = 10\n"
        "stop_timeout   = 5\n"
        "protected      = true\n"
        "role           = \"\"\n";
    fresh();
    CHECK(initk_add_service_text(&reg, "securityk.conf", text, sizeof text - 1) == 0,
          "the full example is accepted");
    CHECK(reg.problem_count == 0, "no problems: %zu", reg.problem_count);
    const struct initk_service *s = svc("securityk");
    CHECK(s != NULL, "it is listed");
    if (s == NULL)
        return;
    CHECK(strcmp(s->file, "securityk.conf") == 0, "file");
    CHECK(strcmp(s->description, "The only writer of the security store and log") == 0,
          "description");
    CHECK(strcmp(s->program, "securityk") == 0, "program");
    const char *argv[SPAWN_MAX_ARGS];
    size_t argc = initk_argv(s, argv, SPAWN_MAX_ARGS);
    CHECK(argc == 3 && strcmp(argv[0], "securityk") == 0 && strcmp(argv[1], "--quiet") == 0 &&
          strcmp(argv[2], "two words") == 0, "argv: %zu", argc);
    CHECK(strcmp(s->user, "root") == 0, "user");
    CHECK(s->need_count == 0 && s->after_count == 0, "no needs, no after");
    CHECK(s->critical && s->critical_known, "critical");
    CHECK(s->restart == INITK_RESTART_ALWAYS, "restart");
    CHECK(s->restart_limit == 3 && s->restart_window_s == 60, "limit and window");
    CHECK(s->ready == INITK_READY_NOTIFY, "ready");
    CHECK(s->start_timeout_s == 10 && s->stop_timeout_s == 5, "timeouts");
    CHECK(s->protect_requested && s->protect, "protected, and honoured for securityk");
    CHECK(s->role == INITK_ROLE_NONE, "role");
    CHECK(s->exclusion == INITK_INCLUDED, "included");
}

static void test_defaults(void)
{
    fresh();
    CHECK(add("mini.conf", "[service]\nprogram = p\n") == 0, "a bare word is text");
    const struct initk_service *s = svc("mini");
    if (s == NULL) {
        CHECK(false, "mini listed");
        return;
    }
    CHECK(strcmp(s->program, "p") == 0 && s->argument_count == 0, "program, no arguments");
    CHECK(strcmp(s->user, "root") == 0, "user root");
    CHECK(!s->critical && s->critical_known, "not critical");
    CHECK(s->restart == INITK_RESTART_ON_FAILURE, "restart on-failure");
    CHECK(s->restart_limit == 3 && s->restart_window_s == 60, "3 within 60 s");
    CHECK(s->ready == INITK_READY_STARTED, "ready started");
    CHECK(s->start_timeout_s == 10 && s->stop_timeout_s == 5, "10 s and 5 s");
    CHECK(!s->protect_requested && !s->protect && s->role == INITK_ROLE_NONE, "plain");
    const char *argv[SPAWN_MAX_ARGS];
    CHECK(initk_argv(s, argv, SPAWN_MAX_ARGS) == 1 && strcmp(argv[0], "p") == 0, "argv");
}

static void test_names(void)
{
    CHECK(initk_name_valid("a") && initk_name_valid("Net-2_x"), "valid names");
    CHECK(initk_name_valid("abcdefghijklmnopqrstuvwxyz01234"), "31 characters");
    CHECK(!initk_name_valid("abcdefghijklmnopqrstuvwxyz012345"), "32 characters");
    CHECK(!initk_name_valid("") && !initk_name_valid("a.b") && !initk_name_valid("a b") &&
          !initk_name_valid("a/b"), "invalid names");

    fresh();
    CHECK(add("a b.conf", "[service]\nprogram = p\n") == -EINVAL &&
          problem("a b.conf", 0, "not a service file name") && reg.count == 0, "space");
    CHECK(add("notes.txt", "[service]\nprogram = p\n") == -EINVAL &&
          problem("notes.txt", 0, "<name>.conf"), "not .conf");
    CHECK(add(".conf", "[service]\nprogram = p\n") == -EINVAL, "empty name");
    CHECK(add("abcdefghijklmnopqrstuvwxyz012345.conf", "[service]\nprogram = p\n") == -EINVAL,
          "a 32-character name");
    CHECK(add("abcdefghijklmnopqrstuvwxyz01234.conf", "[service]\nprogram = p\n") == 0,
          "a 31-character name");
    CHECK(add("/res/services/x.conf", "[service]\nprogram = p\n") == 0 && svc("x") != NULL &&
          strcmp(svc("x")->file, "x.conf") == 0, "a path: the base name counts");
    CHECK(add("x.conf", "[service]\nprogram = p\n") == -EINVAL &&
          problem("x.conf", 0, "already a service named 'x'"), "the same name twice");
    CHECK(reg.count == 2, "two listed: %zu", reg.count);

    CHECK(accepted("[service]\nname = \"t\"\nprogram = p\n"), "name = the file's name");
    CHECK(refused("[service]\nname = \"u\"\nprogram = p\n", 2, "must be the same"),
          "name must match the file");
    CHECK(refused("[service]\nname = 5\nprogram = p\n", 2, "must be text"), "name: a number");
}

static void test_rules(void)
{
    /* program */
    CHECK(refused("[service]\ndescription = \"x\"\n", 0, "program is missing"), "no program");
    CHECK(refused("[service]\nprogram = \"\"\n", 2, "must not be empty"), "empty program");
    CHECK(refused("[service]\nprogram = \"a/b\"\n", 2, "not a program name"), "a folder");
    CHECK(refused("[service]\nprogram = \"..\"\n", 2, "not a program name"), "..");
    CHECK(refused("[service]\nprogram = \"missing-thing\"\n", 2, "not in /bin"), "not in /bin");
    CHECK(refused("[service]\nprogram = 7\n", 2, "must be text"), "a number");

    /* arguments */
    CHECK(refused("[service]\nprogram = p\narguments = \"-v\"\n", 3, "must be a list"),
          "arguments not a list");
    CHECK(refused("[service]\nprogram = p\narguments = [\"-n\", 5]\n", 3, "item 2 is not text"),
          "a number argument");
    CHECK(refused("[service]\nprogram = p\narguments = [\"a\\nb\"]\n", 3, "control character"),
          "a new line in an argument");
    char text[512];
    char list[400] = "";
    for (int k = 0; k < INITK_ARGUMENTS_MAX; k++)
        strlcpy(list + strlen(list), k ? ", \"a\"" : "\"a\"", sizeof list - strlen(list));
    snprintf(text, sizeof text, "[service]\nprogram = p\narguments = [%s]\n", list);
    CHECK(accepted(text), "%d arguments", INITK_ARGUMENTS_MAX);
    if (svc("t") != NULL)
        CHECK(svc("t")->argument_count == INITK_ARGUMENTS_MAX, "all kept");
    snprintf(text, sizeof text, "[service]\nprogram = p\narguments = [%s, \"b\"]\n", list);
    CHECK(refused(text, 3, "at most 31"), "one argument too many");

    /* user */
    CHECK(accepted("[service]\nprogram = p\nuser = \"user\"\n"), "user user");
    CHECK(refused("[service]\nprogram = p\nuser = \"Root\"\n", 3, "not an account name"),
          "capital letters");
    CHECK(refused("[service]\nprogram = p\nuser = \"nobody\"\n", 3, "no account 'nobody'"),
          "nobody");
    fresh();
    CHECK(add("t.conf", "[service]\nprogram = p\nuser = \"ghost\"\n") == 0 &&
          reg.problem_count == 0 && svc("t")->user_unknown_line == 3,
          "an account not published yet: noted, not a problem at load");
    initk_prepare(&reg, "");
    CHECK(problem("t.conf", 3, "no account 'ghost', and no account service") &&
          initk_error_count(&reg) == 0, "...a warning when no account service will make it");
    fresh();
    CHECK(add("t.conf", "[service]\nprogram = p\nuser = \"ghost\"\n") == 0 &&
          add("a.conf", "[service]\nprogram = accountk\nrole = \"accounts\"\n") == 0,
          "an account service is there");
    initk_prepare(&reg, "");
    CHECK(!problem(NULL, ANY_LINE, "no account 'ghost'"),
          "...so a service account not published yet is no problem");

    /* needs / after (names; whether they are services is the graph's) */
    CHECK(refused("[service]\nprogram = p\nneeds = \"net\"\n", 3, "must be a list"),
          "needs not a list");
    CHECK(refused("[service]\nprogram = p\nneeds = [\"a b\"]\n", 3, "item 1 is not a service"),
          "a bad name");
    CHECK(refused("[service]\nprogram = p\nafter = [\"a\", \"a\"]\n", 3, "'a' twice"),
          "a name twice");
    char names[400] = "";
    for (int k = 0; k < INITK_NEEDS_MAX; k++) {
        char one[16];
        snprintf(one, sizeof one, "%s\"n%d\"", k ? ", " : "", k);
        strlcpy(names + strlen(names), one, sizeof names - strlen(names));
    }
    snprintf(text, sizeof text, "[service]\nprogram = p\nneeds = [%s]\n", names);
    CHECK(accepted(text) && svc("t")->need_count == INITK_NEEDS_MAX, "16 needs");
    snprintf(text, sizeof text, "[service]\nprogram = p\nneeds = [%s, \"x\"]\n", names);
    CHECK(refused(text, 3, "at most 16"), "17 needs");
    snprintf(text, sizeof text, "[service]\nprogram = p\nafter = [%s, \"x\"]\n", names);
    CHECK(refused(text, 3, "at most 16"), "17 after");

    /* critical, protected */
    CHECK(refused("[service]\nprogram = p\ncritical = \"yes\"\n", 3, "true or false"),
          "critical in quotes");
    CHECK(!svc("t")->critical_known, "critical unknown after a bad line");
    CHECK(refused("[service]\nprogram = p\ncritical = [true\n", 3, "no closing"),
          "a critical line the parser can't read");
    CHECK(!svc("t")->critical_known, "critical unknown after an unreadable line");
    CHECK(accepted("[service]\nprogram = p\ncritical = yes\n") && svc("t")->critical,
          "yes is true");

    /* restart, ready, role */
    CHECK(accepted("[service]\nprogram = p\nrestart = never\n") &&
          svc("t")->restart == INITK_RESTART_NEVER, "never");
    CHECK(accepted("[service]\nprogram = p\nrestart = \"on-failure\"\n") &&
          svc("t")->restart == INITK_RESTART_ON_FAILURE, "on-failure");
    CHECK(refused("[service]\nprogram = p\nrestart = \"Always\"\n", 3, "\"always\", "),
          "letter case counts");
    CHECK(refused("[service]\nprogram = p\nrestart = sometimes\n", 3, "on-failure"),
          "an unknown restart");
    CHECK(refused("[service]\nprogram = p\nready = later\n", 3, "\"started\" or \"notify\""),
          "an unknown ready");
    CHECK(refused("[service]\nprogram = p\nready = on\n", 3, "\"started\" or \"notify\""),
          "ready = on (a boolean)");
    CHECK(accepted("[service]\nprogram = p\nrole = session\n") &&
          svc("t")->role == INITK_ROLE_SESSION, "role session");
    CHECK(accepted("[service]\nprogram = p\nrole = net\n") &&
          svc("t")->role == INITK_ROLE_NET, "role net");
    CHECK(accepted("[service]\nprogram = p\nrole = accounts\n") &&
          svc("t")->role == INITK_ROLE_ACCOUNTS, "role accounts");
    CHECK(refused("[service]\nprogram = p\nrole = desktop\n", 3, "\"accounts\" or \"disks\""),
          "an unknown role");

    /* numbers */
    CHECK(accepted("[service]\nprogram = p\nrestart_limit = 0\nrestart_window = 1\n"),
          "limit 0, window 1");
    CHECK(accepted("[service]\nprogram = p\nrestart_limit = 100\nrestart_window = 3600\n"),
          "limit 100, window 3600");
    CHECK(refused("[service]\nprogram = p\nrestart_limit = -1\n", 3, "from 0 to 100"),
          "limit -1");
    CHECK(refused("[service]\nprogram = p\nrestart_limit = 101\n", 3, "from 0 to 100"),
          "limit 101");
    CHECK(refused("[service]\nprogram = p\nrestart_window = 0\n", 3, "from 1 to 3600"),
          "window 0");
    CHECK(refused("[service]\nprogram = p\nrestart_window = 3601\n", 3, "from 1 to 3600"),
          "window 3601");
    CHECK(accepted("[service]\nprogram = p\nstart_timeout = 1\nstop_timeout = 600\n"),
          "timeouts 1 and 600");
    CHECK(refused("[service]\nprogram = p\nstart_timeout = 0\n", 3, "from 1 to 600"),
          "start_timeout 0");
    CHECK(refused("[service]\nprogram = p\nstart_timeout = 601\n", 3, "from 1 to 600"),
          "start_timeout 601");
    CHECK(refused("[service]\nprogram = p\nstop_timeout = 0\n", 3, "from 1 to 600"),
          "stop_timeout 0");
    CHECK(refused("[service]\nprogram = p\nstop_timeout = 601\n", 3, "from 1 to 600"),
          "stop_timeout 601");
    CHECK(refused("[service]\nprogram = p\nstop_timeout = \"10\"\n", 3, "whole number"),
          "a number in quotes");

    /* description */
    CHECK(refused("[service]\nprogram = p\ndescription = \"a\\tb\"\n", 3, "control character"),
          "a tab in the description");
    memset(text, 0, sizeof text);
    snprintf(text, sizeof text, "[service]\nprogram = p\ndescription = \"%0128d\"\n", 0);
    CHECK(refused(text, 3, "longer than 127"), "a description too long");

    /* the file's shape */
    CHECK(refused("program = p\n[service]\n", 1, "above [service]"), "above the section");
    CHECK(refused("[service]\nprogram = p\n[other]\nx = 1\n", 3, "[other] is not a section"),
          "another section");
    CHECK(refused("[service]\nprogram = p\nrestrat = always\n", 3, "'restrat' is not a setting"),
          "a typo");
    CHECK(refused("[service]\nprogram = p\nprogram = q\n", 3, "set twice (first on line 2)"),
          "a setting twice");
    CHECK(refused("[service]\nprogram = p\nthis is not a setting\n", 3, "not understood"),
          "a line the parser can't read");
    CHECK(refused("", 0, "no [service] section"), "an empty file");
    CHECK(refused("# only a comment\n", 0, "no [service] section"), "only a comment");
    fresh();
    CHECK(initk_add_service_text(&reg, "t.conf", "[service]\0program = p\n", 22) == -EINVAL &&
          problem("t.conf", 0, "not a text file"), "a 0 byte");
    static char huge[SETTINGS_FILE_MAX + 2];
    memset(huge, '#', sizeof huge);
    fresh();
    CHECK(initk_add_service_text(&reg, "t.conf", huge, sizeof huge) == -EINVAL &&
          problem("t.conf", 0, "bigger than 64 KiB") && svc("t") != NULL &&
          svc("t")->exclusion == INITK_REFUSED, "a file too big");

    /* Every problem of a file, not only the first; and the other files
     * still count. */
    fresh();
    CHECK(add("bad.conf", "[service]\nrestart = maybe\nready = soon\nstop_timeout = 0\n") ==
          -EINVAL, "bad refused");
    CHECK(problem("bad.conf", 2, "restart") && problem("bad.conf", 3, "ready") &&
          problem("bad.conf", 4, "stop_timeout") && problem("bad.conf", 0, "program is missing"),
          "four problems reported");
    CHECK(add("good.conf", "[service]\nprogram = p\n") == 0, "good accepted after bad");
    CHECK(initk_error_count(&reg) == 4, "4 errors: %zu", initk_error_count(&reg));

    /* protected */
    fresh();
    CHECK(add("other.conf", "[service]\nprogram = p\nprotected = true\n") == 0,
          "protected elsewhere: still accepted");
    CHECK(problem("other.conf", 3, "only honoured") && reg.problems[0].severity == INITK_WARNING,
          "with a warning");
    CHECK(svc("other")->protect_requested && !svc("other")->protect, "not honoured");
    CHECK(initk_error_count(&reg) == 0, "a warning is not an error");
    CHECK(add("securityk.conf", "[service]\nprogram = notsecurityk\nprotected = true\n") == 0 &&
          !svc("securityk")->protect && problem("securityk.conf", 3, "only honoured"),
          "securityk running another program: not protected");
    CHECK(add("accountk.conf", "[service]\nprogram = accountk\nprotected = true\n"
                               "role = accounts\n") == 0 && svc("accountk")->protect,
          "accountk as the account service: protected");
    CHECK(add("accountk2.conf", "[service]\nprogram = accountk\nprotected = true\n") == 0 &&
          !svc("accountk2")->protect, "another name: not protected");
}

static void test_limit(void)
{
    fresh();
    bool all = true;
    for (int k = 0; k < INITK_SERVICES_MAX; k++) {
        char name[16];
        snprintf(name, sizeof name, "s%d", k);
        all = all && add_with(name, "") == 0;
    }
    CHECK(all && reg.count == INITK_SERVICES_MAX, "64 services");
    CHECK(add_with("one-more", "") == -ENOSPC && problem("one-more.conf", 0, "more than 64"),
          "the 65th is not read");
    CHECK(reg.count == INITK_SERVICES_MAX, "still 64");
}

/* -------------------------------------------------------------- graph -- */

static void test_graph(void)
{
    /* Names that aren't services. */
    fresh();
    add_with("a", "needs = [\"nothing\"]\n");
    add_with("b", "after = [\"nowhere\"]\n");
    initk_prepare(&reg, "");
    CHECK(svc("a")->exclusion == INITK_REFUSED && problem("a.conf", 3, "no such service"),
          "needs a missing service");
    CHECK(svc("b")->exclusion == INITK_REFUSED && problem("b.conf", 3, "'nowhere'"),
          "after a missing service");
    CHECK(svc("a")->run.state == INITK_FAILED && !svc("a")->run.wanted, "refused: failed");

    /* A cycle of two; who needs it; who is only after it. */
    fresh();
    add_with("a", "needs = [\"b\"]\n");
    add_with("b", "needs = [\"a\"]\n");
    add_with("c", "needs = [\"a\"]\n");
    add_with("d", "after = [\"a\"]\n");
    initk_prepare(&reg, "");
    CHECK(svc("a")->exclusion == INITK_IN_CYCLE && svc("b")->exclusion == INITK_IN_CYCLE,
          "both in the cycle");
    CHECK(problem("a.conf", 3, "cycle between a and b (a needs b, b needs a)"),
          "reported with members and edges");
    CHECK(svc("c")->exclusion == INITK_NEEDS_BROKEN &&
          strstr(svc("c")->excluded_why, "'a'") != NULL &&
          strstr(svc("c")->excluded_why, "cycle") != NULL, "c: %s", svc("c")->excluded_why);
    CHECK(svc("c")->run.state == INITK_FAILED, "c failed");
    CHECK(svc("d")->exclusion == INITK_INCLUDED, "d (only after a) still starts");
    CHECK(initk_may_start(&reg, 3, 0), "and may start at once: a will never start");
    CHECK(!initk_may_start(&reg, 0, 0) && !initk_may_start(&reg, 2, 0), "the others never");

    /* A cycle of three, through an `after`. */
    fresh();
    add_with("a", "needs = [\"b\"]\n");
    add_with("b", "after = [\"c\"]\n");
    add_with("c", "needs = [\"a\"]\n");
    add_with("free", "");
    initk_prepare(&reg, "");
    CHECK(svc("a")->exclusion == INITK_IN_CYCLE && svc("b")->exclusion == INITK_IN_CYCLE &&
          svc("c")->exclusion == INITK_IN_CYCLE, "three in the cycle");
    CHECK(problem("a.conf", 3, "a, b and c (a needs b, b after c, c needs a)"),
          "the three-node cycle reported");
    CHECK(svc("free")->exclusion == INITK_INCLUDED, "a service outside it starts");

    /* A service that waits for itself. */
    fresh();
    add_with("self", "needs = [\"self\"]\n");
    add_with("me", "after = [\"me\"]\n");
    initk_prepare(&reg, "");
    CHECK(svc("self")->exclusion == INITK_IN_CYCLE &&
          problem("self.conf", 3, "self waits for itself (self needs itself)"), "needs itself");
    CHECK(svc("me")->exclusion == INITK_IN_CYCLE &&
          problem("me.conf", 3, "me after itself"), "after itself");

    /* Needs on a refused service. */
    fresh();
    add_with("broken", "restart = maybe\ncritical = true\n");
    add_with("user1", "needs = [\"broken\"]\ncritical = true\n");
    add_with("user2", "needs = [\"user1\"]\n");
    initk_prepare(&reg, "");
    CHECK(svc("user1")->exclusion == INITK_NEEDS_BROKEN &&
          strstr(svc("user1")->excluded_why, "its file has problems") != NULL,
          "needs a refused one: %s", svc("user1")->excluded_why);
    CHECK(svc("user2")->exclusion == INITK_NEEDS_BROKEN, "and so on, down the chain");
    CHECK(initk_outcome(&reg) == INITK_OUTCOME_RESCUE, "a critical one can't start: rescue");

    /* Boot options. */
    fresh();
    add_with("net", "critical = true\n");
    add_with("web", "needs = [\"net\"]\n");
    add_with("shop", "needs = [\"web\"]\n");
    add_with("clock", "");
    initk_prepare(&reg, "quiet securityk=off service.net=off service.nope=off service.clock=on");
    CHECK(svc("net")->exclusion == INITK_DISABLED &&
          strstr(svc("net")->excluded_why, "service.net=off") != NULL, "net off");
    CHECK(svc("web")->exclusion == INITK_NEEDS_DISABLED &&
          strstr(svc("web")->excluded_why, "'net', which is off") != NULL, "web left out");
    CHECK(svc("shop")->exclusion == INITK_NEEDS_DISABLED, "shop left out too");
    CHECK(svc("net")->run.state == INITK_STOPPED && !svc("net")->run.wanted &&
          svc("shop")->run.state == INITK_STOPPED, "stopped, not failed");
    CHECK(svc("clock")->exclusion == INITK_INCLUDED, "=on means nothing: clock still in");
    CHECK(problem("", 0, "'service.nope=off': there is no such service") &&
          problem("", 0, "'service.clock=on' not understood"), "bad options are reported");
    CHECK(!problem("", 0, "quiet") && !problem("", 0, "securityk=off"),
          "other options are not ours");
    CHECK(initk_outcome(&reg) == INITK_OUTCOME_NONE, "off is not failed: no rescue");
    CHECK(initk_error_count(&reg) == 0, "option problems are warnings");

    /* Off wins over a broken file, and breaks a cycle. */
    fresh();
    add_with("broken", "critical = true\nrestart = maybe\n");
    add_with("a", "needs = [\"b\"]\n");
    add_with("b", "after = [\"a\"]\n");
    initk_prepare(&reg, "service.broken=off service.a=off");
    CHECK(svc("broken")->exclusion == INITK_DISABLED && svc("broken")->run.state == INITK_STOPPED,
          "a broken file turned off: stopped");
    CHECK(problem("broken.conf", 4, "restart"), "its problem is still reported");
    CHECK(svc("a")->exclusion == INITK_DISABLED && svc("b")->exclusion == INITK_INCLUDED,
          "a off: b (only after a) starts, no cycle left");
    CHECK(initk_outcome(&reg) == INITK_OUTCOME_NONE, "no rescue");

    /* Off and broken at once: broken wins (it is the mistake). */
    fresh();
    add_with("d", "");
    add_with("r", "restart = maybe\n");
    add_with("x", "needs = [\"d\", \"y\"]\n");
    add_with("y", "needs = [\"r\"]\n");
    initk_prepare(&reg, "service.d=off");
    CHECK(svc("x")->exclusion == INITK_NEEDS_BROKEN && svc("x")->run.state == INITK_FAILED,
          "x needs an off one and a broken one: %d", svc("x")->exclusion);

    /* Two session services. */
    fresh();
    add_with("s1", "role = session\n");
    add_with("s2", "role = session\n");
    add_with("s3", "");
    initk_prepare(&reg, "");
    CHECK(svc("s1")->exclusion == INITK_REFUSED && svc("s2")->exclusion == INITK_REFUSED &&
          problem("s1.conf", 0, "only one may be the session") &&
          svc("s3")->exclusion == INITK_INCLUDED, "both refused");
    char why[256];
    CHECK(initk_core_missing(&reg, 3, "/res/services", why, sizeof why) &&
          strstr(why, "account service") != NULL, "no account service: %s", why);

    /* What a boot can't do without (review fix 1). */
    fresh();
    add_with("acc", "role = accounts\n");
    add_with("ses", "role = session\nneeds = [\"acc\"]\n");
    add_with("net", "");
    initk_prepare(&reg, "");
    CHECK(!initk_core_missing(&reg, 3, "/res/services", why, sizeof why), "both there: boots");
    initk_prepare(&reg, "service.net=off");
    CHECK(!initk_core_missing(&reg, 3, "/res/services", why, sizeof why),
          "an optional one off: still boots");
    CHECK(initk_core_missing(&reg, -2, "/res/services", why, sizeof why) &&
          strstr(why, "can't be read") != NULL, "folder unreadable: %s", why);

    fresh();
    add_with("acc", "role = accounts\n");
    add_with("ses", "role = session\nneeds = [\"acc\"]\n");
    initk_prepare(&reg, "service.ses=off");
    CHECK(initk_core_missing(&reg, 2, "/res/services", why, sizeof why) &&
          strstr(why, "session service ses is off for this boot (service.ses=off)") != NULL,
          "session turned off: %s", why);

    fresh();
    add_with("acc", "role = accounts\n");
    add_with("ses", "role = session\nneeds = [\"acc\"]\n");
    initk_prepare(&reg, "service.acc=off");
    CHECK(initk_core_missing(&reg, 2, "/res/services", why, sizeof why) &&
          strstr(why, "account service acc is off") != NULL, "accounts turned off: %s", why);

    fresh();
    add_with("acc", "role = accounts\n");
    add_with("other", "");
    initk_prepare(&reg, "");
    CHECK(initk_core_missing(&reg, 2, "/res/services", why, sizeof why) &&
          strstr(why, "no session service") != NULL, "no session file: %s", why);

    fresh();
    initk_prepare(&reg, "");
    CHECK(initk_core_missing(&reg, 0, "/res/services", why, sizeof why) &&
          strstr(why, "has no service files") != NULL, "empty folder: %s", why);
}

/* A start order over a sequence of events, with the real functions. */
static void test_order(void)
{
    fresh();
    add_with("base", "ready = notify\ncritical = true\n");
    add_with("log", "after = [\"base\"]\n");
    add_with("net", "needs = [\"base\"]\n");
    add_with("web", "needs = [\"net\"]\nafter = [\"log\"]\n");
    add_with("lone", "");
    initk_prepare(&reg, "");
    int base = initk_find(&reg, "base"), log = initk_find(&reg, "log"),
        net = initk_find(&reg, "net"), web = initk_find(&reg, "web"),
        lone = initk_find(&reg, "lone");

    unsigned wave[INITK_SERVICES_MAX];
    unsigned waves = initk_start_waves(&reg, wave);
    CHECK(waves == 3 && wave[base] == 1 && wave[lone] == 1 && wave[log] == 2 &&
          wave[net] == 2 && wave[web] == 3, "start waves %u: %u %u %u %u %u", waves,
          wave[base], wave[lone], wave[log], wave[net], wave[web]);
    waves = initk_stop_waves(&reg, wave);
    /* At shutdown `after` is reversed too: log stops after web. */
    CHECK(waves == 3 && wave[web] == 1 && wave[log] == 2 && wave[lone] == 1 && wave[net] == 2 &&
          wave[base] == 3, "stop waves %u: %u %u %u %u %u", waves, wave[web], wave[log],
          wave[lone], wave[net], wave[base]);

    struct initk_step st;
    uint64_t now = 1000;
    CHECK(initk_may_start(&reg, base, now) && initk_may_start(&reg, lone, now), "base, lone");
    CHECK(!initk_may_start(&reg, log, now), "log waits: base is about to start");
    CHECK(!initk_may_start(&reg, net, now) && !initk_may_start(&reg, web, now), "net, web wait");
    initk_on_started(&reg.services[base], 10, now, &st);
    initk_on_started(&reg.services[lone], 11, now, &st);
    CHECK(reg.services[base].run.state == INITK_STARTING, "base starting (notify)");
    CHECK(!initk_may_start(&reg, log, now) && !initk_may_start(&reg, net, now),
          "while base is starting: neither");
    CHECK(!initk_may_start(&reg, base, now), "base is not started twice");
    now += 300;
    CHECK(initk_on_ready(&reg.services[base], now, &st), "base ready");
    CHECK(initk_may_start(&reg, log, now) && initk_may_start(&reg, net, now), "log, net may");
    CHECK(!initk_may_start(&reg, web, now), "web: net not ready, log not started");
    initk_on_started(&reg.services[net], 12, now, &st);
    CHECK(!initk_may_start(&reg, web, now), "web: log is still about to start");
    initk_on_started(&reg.services[log], 13, now, &st);
    CHECK(initk_may_start(&reg, web, now), "web may now");
    initk_on_started(&reg.services[web], 14, now, &st);
    CHECK(initk_next_deadline(&reg) == UINT64_MAX, "no deadlines when all are ready");

    /* Shutdown: web first, base last. */
    initk_begin_shutdown(&reg);
    CHECK(!initk_may_start(&reg, web, now), "nothing starts during shutdown");
    CHECK(!initk_may_stop(&reg, base) && !initk_may_stop(&reg, net),
          "base and net are needed");
    CHECK(initk_may_stop(&reg, web) && initk_may_stop(&reg, lone), "web, lone may stop");
    CHECK(!initk_may_stop(&reg, log), "log waits: web starts after it, so stops before it");
    initk_on_stop_request(&reg.services[web], "shutdown", now, &st);
    CHECK(st.action == INITK_ACTION_TERMINATE && reg.services[web].run.state == INITK_STOPPING,
          "web stopping");
    CHECK(!initk_may_stop(&reg, net), "net waits while web is stopping");
    CHECK(initk_next_deadline(&reg) == now + 5000, "web's SIGKILL deadline");
    initk_on_exit(&reg.services[web], EXIT_KILLED, now + 10, &st);
    CHECK(initk_may_stop(&reg, net) && initk_may_stop(&reg, log),
          "net and log may stop once web has");
    initk_on_stop_request(&reg.services[net], "shutdown", now, &st);
    initk_on_exit(&reg.services[net], 0, now, &st);
    CHECK(!initk_may_stop(&reg, base), "base waits for log (after it)");
    initk_on_stop_request(&reg.services[log], "shutdown", now, &st);
    initk_on_exit(&reg.services[log], 0, now, &st);
    CHECK(initk_may_stop(&reg, base), "then base");
    CHECK(!initk_all_stopped(&reg), "not all stopped yet");
    for (int i = 0; i < (int)reg.count; i++) {
        if (reg.services[i].run.state == INITK_READY) {
            initk_on_stop_request(&reg.services[i], "shutdown", now, &st);
            initk_on_exit(&reg.services[i], 0, now, &st);
        }
    }
    CHECK(initk_all_stopped(&reg), "all stopped");
    CHECK(!initk_may_start(&reg, base, now), "and none restarts");

    /* `after` asks nothing of a service that is not going to start. */
    fresh();
    add_with("first", "");
    add_with("second", "after = [\"first\"]\n");
    add_with("needy", "needs = [\"first\"]\n");
    add_with("third", "after = [\"needy\"]\n");
    initk_prepare(&reg, "");
    int first = initk_find(&reg, "first"), second = initk_find(&reg, "second"),
        third = initk_find(&reg, "third");
    initk_on_stop_request(&reg.services[first], "stop asked for by root", 0, &st);
    CHECK(!st.changed && !reg.services[first].run.wanted, "first: not wanted");
    CHECK(initk_may_start(&reg, second, 0), "second doesn't wait for a stopped first");
    CHECK(initk_may_start(&reg, third, 0), "nor third for needy, which waits for first");

    /* Reversed `after` is for the shutdown only: root stopping a service
     * does not wait for one that merely starts after it (that one keeps
     * running). */
    fresh();
    add_with("early", "");
    add_with("late", "after = [\"early\"]\n");
    initk_prepare(&reg, "");
    int early = initk_find(&reg, "early"), late = initk_find(&reg, "late");
    initk_on_started(&reg.services[early], 30, 0, &st);
    initk_on_started(&reg.services[late], 31, 0, &st);
    CHECK(initk_may_stop(&reg, early), "early may stop alone while late runs");
    initk_begin_shutdown(&reg);
    CHECK(!initk_may_stop(&reg, early) && initk_may_stop(&reg, late),
          "at shutdown: late first");

    /* A service waiting to restart holds nobody up, and waits its pause. */
    fresh();
    add_with("flaky", "restart = always\n");
    add_with("later", "after = [\"flaky\"]\n");
    add_with("user", "needs = [\"flaky\"]\n");
    initk_prepare(&reg, "");
    int flaky = initk_find(&reg, "flaky"), later = initk_find(&reg, "later"),
        user = initk_find(&reg, "user");
    initk_on_started(&reg.services[flaky], 20, 0, &st);
    initk_on_exit(&reg.services[flaky], 1, 100, &st);
    CHECK(reg.services[flaky].run.state == INITK_WAITING, "flaky waits");
    CHECK(initk_may_start(&reg, later, 100), "later goes ahead");
    CHECK(!initk_may_start(&reg, user, 100), "user needs it ready");
    CHECK(!initk_may_start(&reg, flaky, 599) && initk_may_start(&reg, flaky, 600),
          "flaky starts again after 0.5 s, not before");
    CHECK(initk_next_deadline(&reg) == 600, "the deadline is the end of the pause");

    /* A need that failed: the one that waits for it fails too. */
    fresh();
    add_with("dep", "restart = never\n");
    add_with("top", "needs = [\"dep\"]\ncritical = true\n");
    initk_prepare(&reg, "");
    int dep = initk_find(&reg, "dep"), top = initk_find(&reg, "top");
    CHECK(initk_failed_need(&reg, top) == -1, "no failed need yet");
    initk_on_spawn_failed(&reg.services[dep], -ENOENT, 0, &st);
    CHECK(reg.services[dep].run.state == INITK_FAILED && st.outcome == INITK_OUTCOME_DEGRADED,
          "dep failed: degraded");
    CHECK(initk_failed_need(&reg, top) == dep, "top's need failed");
    CHECK(initk_on_need_failed(&reg.services[top], "dep", 0, &st) &&
          reg.services[top].run.state == INITK_FAILED && st.outcome == INITK_OUTCOME_RESCUE,
          "top failed: it is critical, rescue");
    CHECK(strcmp(st.line[0], "top: stopped -> failed (needs 'dep', which failed)") == 0,
          "line: %s", st.line[0]);
    CHECK(initk_outcome(&reg) == INITK_OUTCOME_RESCUE, "the system outcome too");
}

/* ------------------------------------------------------------- policy -- */

static struct initk_service *one(const char *lines)
{
    fresh();
    add_with("svc", lines);
    initk_prepare(&reg, "");
    return svc("svc");
}

static struct initk_step st;
static int64_t next_pid = 100;

static void start(struct initk_service *s, uint64_t now)
{
    initk_on_started(s, next_pid++, now, &st);
}

static void test_format(void)
{
    char t[24];
    initk_format_ms(500, t, sizeof t);
    CHECK(strcmp(t, "0.5 s") == 0, "%s", t);
    initk_format_ms(30000, t, sizeof t);
    CHECK(strcmp(t, "30 s") == 0, "%s", t);
    initk_format_ms(1250, t, sizeof t);
    CHECK(strcmp(t, "1.25 s") == 0, "%s", t);
    initk_format_ms(5, t, sizeof t);
    CHECK(strcmp(t, "0.005 s") == 0, "%s", t);
    CHECK(strcmp(initk_state_name(INITK_WAITING), "waiting to restart") == 0, "state name");
}

static void test_ready_kinds(void)
{
    struct initk_service *s = one("");
    CHECK(initk_on_started(s, 7, 1000, &st) && st.changed && st.lines == 2, "two changes");
    CHECK(strcmp(st.line[0], "svc: stopped -> starting (started, process 7)") == 0,
          "line 1: %s", st.line[0]);
    CHECK(strcmp(st.line[1], "svc: starting -> ready (ready = started: ready at once)") == 0,
          "line 2: %s", st.line[1]);
    CHECK(st.from == INITK_STOPPED && st.to == INITK_READY && s->run.state == INITK_READY &&
          s->run.pid == 7, "ready at once");
    CHECK(!initk_on_ready(s, 1100, &st) && !st.changed, "a ready message changes nothing");
    CHECK(!initk_on_started(s, 8, 1100, &st), "not started twice");

    s = one("ready = notify\nstart_timeout = 10\n");
    CHECK(!initk_on_ready(s, 0, &st), "ready while stopped: ignored");
    start(s, 1000);
    CHECK(s->run.state == INITK_STARTING && s->run.deadline_ms == 11000 && st.lines == 1,
          "notify: starting, deadline 10 s");
    CHECK(strstr(st.line[0], "ready within 10 s") != NULL, "%s", st.line[0]);
    CHECK(initk_next_deadline(&reg) == 11000, "the loop wakes then");
    CHECK(!initk_tick(s, 10999, &st), "not yet");
    CHECK(initk_on_ready(s, 2500, &st) && s->run.state == INITK_READY, "ready");
    CHECK(strcmp(st.line[0], "svc: starting -> ready (said it is ready, after 1.5 s)") == 0,
          "%s", st.line[0]);
    CHECK(s->run.deadline_ms == 0 && initk_next_deadline(&reg) == UINT64_MAX,
          "no deadline once ready");

    /* The start deadline. */
    s = one("ready = notify\nstart_timeout = 10\nstop_timeout = 3\n");
    start(s, 0);
    CHECK(initk_tick(s, 10000, &st) && s->run.state == INITK_STOPPING &&
          st.action == INITK_ACTION_TERMINATE, "not ready in time: SIGTERM");
    CHECK(strstr(st.line[0], "starting -> stopping (not ready within 10 s; SIGTERM, SIGKILL "
                 "after 3 s)") != NULL, "%s", st.line[0]);
    CHECK(s->run.deadline_ms == 13000, "the kill deadline");
    CHECK(initk_tick(s, 13000, &st) && st.action == INITK_ACTION_KILL && !st.changed &&
          strcmp(st.line[0], "svc: still running 3 s after SIGTERM: SIGKILL") == 0,
          "SIGKILL: %s", st.line[0]);
    CHECK(initk_tick(s, 16000, &st) && st.action == INITK_ACTION_NONE &&
          strstr(st.line[0], "still not ended 3 s after SIGKILL") != NULL &&
          s->run.deadline_ms == 0, "said once after SIGKILL");
    CHECK(!initk_tick(s, 20000, &st), "and not again");
    CHECK(initk_on_exit(s, EXIT_KILLED, 16500, &st) && s->run.state == INITK_WAITING,
          "a failed start: restarted (on-failure)");
    CHECK(strstr(st.line[0], "stopping -> waiting to restart (not ready within 10 s (then "
                 "killed); starting again in 0.5 s)") != NULL, "%s", st.line[0]);

    /* Ending before saying ready is a failed start, even with code 0. */
    s = one("ready = notify\n");
    start(s, 0);
    initk_on_exit(s, 0, 100, &st);
    CHECK(s->run.state == INITK_WAITING && strstr(s->run.why, "before it was ready") != NULL,
          "exit 0 before ready: %s", s->run.why);
}

static void test_restart_kinds(void)
{
    /* on-failure */
    struct initk_service *s = one("restart = on-failure\n");
    start(s, 0);
    CHECK(initk_on_exit(s, 0, 50, &st) && s->run.state == INITK_STOPPED && !s->run.wanted,
          "on-failure, exit 0: stopped");
    CHECK(strcmp(st.line[0], "svc: ready -> stopped (ended (exit code 0): finished, not "
                 "started again)") == 0, "%s", st.line[0]);
    CHECK(!initk_may_start(&reg, 0, 100000), "and not started again");
    CHECK(!initk_on_exit(s, 0, 60, &st), "an end when nothing runs: ignored");

    s = one("restart = on-failure\n");
    start(s, 0);
    initk_on_exit(s, 3, 50, &st);
    CHECK(s->run.state == INITK_WAITING && s->run.last_exit == 3 && s->run.has_exited,
          "on-failure, exit 3: restarted");
    start(s, s->run.deadline_ms);
    initk_on_exit(s, EXIT_KILLED, 2000, &st);
    CHECK(s->run.state == INITK_WAITING && strstr(st.line[0], "(ended (killed)") != NULL,
          "killed counts as failure: %s", st.line[0]);
    start(s, s->run.deadline_ms);
    CHECK(s->run.restarts == 2, "two restarts: %u", s->run.restarts);
    initk_on_exit(s, EXIT_CRASHED(14), 5000, &st);
    CHECK(s->run.state == INITK_WAITING && strstr(st.line[0], "crashed: Page fault") != NULL,
          "a crash counts as failure (3rd failure, limit 3: one more restart): %s",
          st.line[0]);

    /* always */
    s = one("restart = always\n");
    start(s, 0);
    initk_on_exit(s, 0, 50, &st);
    CHECK(s->run.state == INITK_WAITING, "always, exit 0: restarted");

    /* never */
    s = one("restart = never\n");
    start(s, 0);
    initk_on_exit(s, 0, 50, &st);
    CHECK(s->run.state == INITK_STOPPED && st.outcome == INITK_OUTCOME_NONE,
          "never, exit 0: stopped");
    s = one("restart = never\n");
    start(s, 0);
    initk_on_exit(s, 1, 50, &st);
    CHECK(s->run.state == INITK_FAILED && st.outcome == INITK_OUTCOME_DEGRADED &&
          strstr(st.line[0], "restart = never") != NULL, "never, exit 1: failed");

    /* A crash, the exact line. */
    s = one("restart = always\n");
    start(s, 0);
    initk_on_exit(s, EXIT_CRASHED(14), 50, &st);
    CHECK(strcmp(st.line[0], "svc: ready -> waiting to restart (ended (crashed: Page fault); "
                 "starting again in 0.5 s)") == 0, "%s", st.line[0]);
    CHECK(s->run.deadline_ms == 550, "pause 0.5 s");
    start(s, 550);
    CHECK(strstr(st.line[0], "svc: waiting to restart -> starting (started again (restart 1), "
                 "process ") == st.line[0] && s->run.state == INITK_READY, "%s", st.line[0]);
}

/* The pauses, exactly; the limit; forgetting. */
static void test_backoff(void)
{
    static const uint32_t pauses[] = { 500, 1000, 2000, 4000, 8000, 16000, 30000, 30000, 30000 };
    struct initk_service *s = one("restart = always\nrestart_limit = 100\n"
                                  "restart_window = 3600\n");
    uint64_t now = 0;
    bool exact = true;
    for (size_t k = 0; k < sizeof pauses / sizeof pauses[0]; k++) {
        start(s, now);
        now += 10;
        initk_on_exit(s, 1, now, &st);
        uint64_t pause = s->run.deadline_ms - now;
        if (s->run.state != INITK_WAITING || pause != pauses[k]) {
            printf("  (pause %zu: %lu, wanted %u)\n", k, (unsigned long)pause, pauses[k]);
            exact = false;
        }
        CHECK(!initk_may_start(&reg, 0, s->run.deadline_ms - 1), "not before the pause");
        now = s->run.deadline_ms;
        CHECK(initk_may_start(&reg, 0, now), "after the pause");
    }
    CHECK(exact, "0.5, 1, 2, 4, 8, 16, 30, 30, 30 s");

    /* restart_limit 3 within 60 s: three restarts, the 4th failure fails. */
    s = one("restart = on-failure\nrestart_limit = 3\nrestart_window = 60\n");
    now = 0;
    for (int k = 0; k < 3; k++) {
        start(s, now);
        initk_on_exit(s, 1, now, &st);
        CHECK(s->run.state == INITK_WAITING, "failure %d: restart", k + 1);
        now = s->run.deadline_ms;
    }
    start(s, now);
    initk_on_exit(s, 1, now, &st);
    CHECK(s->run.state == INITK_FAILED && st.outcome == INITK_OUTCOME_DEGRADED,
          "the 4th failure: failed, degraded");
    CHECK(strstr(st.line[0], "restarted 3 times within 60 s already") != NULL, "%s",
          st.line[0]);
    CHECK(s->run.restarts == 3, "3 restarts: %u", s->run.restarts);
    CHECK(!initk_may_start(&reg, 0, now + 100000), "failed: never started by itself");

    /* The same, critical: rescue. */
    s = one("restart_limit = 0\ncritical = true\n");
    start(s, 0);
    initk_on_exit(s, 1, 10, &st);
    CHECK(s->run.state == INITK_FAILED && st.outcome == INITK_OUTCOME_RESCUE &&
          strstr(st.line[0], "restart_limit is 0") != NULL, "critical, limit 0: rescue");

    /* Failures spread out: the old ones are forgotten. Limit 2 in 10 s. */
    s = one("restart = always\nrestart_limit = 2\nrestart_window = 10\n");
    start(s, 0);
    initk_on_exit(s, 1, 0, &st);                    /* restart 1 at 0 */
    start(s, 500);
    initk_on_exit(s, 1, 2000, &st);                 /* restart 2 at 2000, pause 1 s */
    CHECK(s->run.state == INITK_WAITING && s->run.deadline_ms == 3000, "pause 1 s");
    start(s, 3000);
    initk_on_exit(s, 1, 9000, &st);                 /* 0 and 2000 are within 10 s */
    CHECK(s->run.state == INITK_FAILED, "a 3rd within 10 s: failed");

    s = one("restart = always\nrestart_limit = 2\nrestart_window = 10\n");
    start(s, 0);
    initk_on_exit(s, 1, 0, &st);
    start(s, 500);
    initk_on_exit(s, 1, 2000, &st);
    start(s, 3000);
    initk_on_exit(s, 1, 11000, &st);                /* 0 is 11 s ago: forgotten */
    CHECK(s->run.state == INITK_WAITING && s->run.restart_count == 2,
          "one forgotten: restarted (%u remembered)", s->run.restart_count);
    /* ...and that run was ready 8 s, less than the window: no reset. */
    CHECK(s->run.deadline_ms - 11000 == 2000, "pause 2 s: %lu",
          (unsigned long)(s->run.deadline_ms - 11000));

    /* A run that stayed ready a whole window: the pause starts over. */
    s = one("restart = always\nrestart_limit = 100\nrestart_window = 10\n");
    now = 0;
    for (int k = 0; k < 4; k++) {                   /* pauses 0.5, 1, 2, 4 s */
        start(s, now);
        initk_on_exit(s, 1, now, &st);
        now = s->run.deadline_ms;
    }
    CHECK(s->run.backoff_ms == 8000, "the next pause would be 8 s: %u", s->run.backoff_ms);
    start(s, now);
    initk_on_exit(s, 1, now + 9999, &st);           /* ready 9.999 s: not a whole window */
    CHECK(s->run.deadline_ms - (now + 9999) == 8000, "8 s");
    now = s->run.deadline_ms;
    start(s, now);
    initk_on_exit(s, 1, now + 10000, &st);          /* ready 10 s: the whole window */
    CHECK(s->run.deadline_ms - (now + 10000) == 500, "back to 0.5 s: %lu",
          (unsigned long)(s->run.deadline_ms - (now + 10000)));

    /* What the kernel's keeper of securityk did: the third failure within
     * a minute gives up (restart_limit 2). Not critical: degraded. */
    s = one("restart = always\nrestart_limit = 2\nrestart_window = 60\n");
    now = 0;
    for (int k = 0; k < 2; k++) {
        start(s, now);
        initk_on_exit(s, EXIT_KILLED, now + 100, &st);
        CHECK(s->run.state == INITK_WAITING, "keeper: failure %d restarts", k + 1);
        now = s->run.deadline_ms;
    }
    start(s, now);
    initk_on_exit(s, EXIT_KILLED, now + 100, &st);
    CHECK(s->run.state == INITK_FAILED && st.outcome == INITK_OUTCOME_DEGRADED,
          "keeper: the 3rd failure within a minute gives up");
}

/* Audit 16 M5: a ready service with `watchdog = N` must say it is alive
 * at least every N s; silent, it is ended and its restart policy decides
 * (counted like a crash). Without a watchdog nothing waits. */
static void test_watchdog(void)
{
    struct initk_service *s = one("watchdog = 2\n");
    CHECK(s->watchdog_s == 2, "read: %u", s->watchdog_s);
    start(s, 0);
    CHECK(s->run.state == INITK_READY && s->run.deadline_ms == 2000, "armed when ready: %lu",
          (unsigned long)s->run.deadline_ms);
    CHECK(initk_next_deadline(&reg) == 2000, "its deadline wakes the loop");
    CHECK(!initk_on_alive(s, 1500) && s->run.deadline_ms == 3500, "a ping: 2 s more");
    CHECK(!initk_tick(s, 3400, &st) && s->run.state == INITK_READY, "not yet");
    CHECK(initk_tick(s, 3600, &st) && s->run.state == INITK_STOPPING &&
          st.action == INITK_ACTION_TERMINATE && s->run.stop_cause == INITK_STOP_WATCHDOG,
          "silent: ended");
    CHECK(strstr(st.line[0], "watchdog") != NULL, "%s", st.line[0]);
    initk_on_exit(s, EXIT_KILLED, 3700, &st);
    CHECK(s->run.state == INITK_WAITING && s->run.restart_count == 1,
          "then restarted by its policy, counted: %d", (int)s->run.state);

    s = one("ready = notify\nwatchdog = 5\nrestart = never\n");
    start(s, 0);
    CHECK(initk_on_ready(s, 100, &st) && s->run.deadline_ms == 5100, "armed at notify");
    initk_tick(s, 5100, &st);
    initk_on_exit(s, EXIT_KILLED, 5200, &st);
    CHECK(s->run.state == INITK_FAILED, "restart = never: failed");

    s = one("");
    start(s, 0);
    CHECK(s->run.state == INITK_READY && s->run.deadline_ms == 0 &&
          initk_next_deadline(&reg) == UINT64_MAX, "no watchdog: nothing waits");
    CHECK(!initk_tick(s, 100000000, &st) && s->run.state == INITK_READY, "never ended");

    fresh();
    add_with("big", "watchdog = 601\n");
    CHECK(reg.problem_count > 0, "a watchdog past 600 s is refused");
}

/* K1430: a service's limits are read and checked, and a service the
 * kernel ended at a limit is restarted by its rules with the limit named
 * (a kill with code 0 or not: always a failure). */
static void test_limits(void)
{
    struct initk_service *s = one("memory_max_mib = 64\nprocesses_max = 4\nfiles_max = 32\n"
                                  "cpu_max_permille = 250\n");
    CHECK(s->memory_max_mib == 64 && s->processes_max == 4 && s->files_max == 32 &&
          s->cpu_max_permille == 250 && initk_has_limits(s), "read");
    s = one("");
    CHECK(!initk_has_limits(s), "none by default");
    s = one("files_max = 0\n");
    CHECK(!initk_has_limits(s), "0 is none");
    fresh();
    add_with("few", "files_max = 2\n");
    CHECK(reg.problem_count > 0, "files_max 1 or 2 refused");
    fresh();
    add_with("many", "files_max = 129\n");
    CHECK(reg.problem_count > 0, "files_max past the table refused");
    fresh();
    add_with("cpu", "cpu_max_permille = 1001\n");
    CHECK(reg.problem_count > 0, "a cap past the machine refused");
    fresh();
    add_with("word", "memory_max_mib = \"64M\"\n");
    CHECK(reg.problem_count > 0, "a word for a number refused");

    s = one("memory_max_mib = 64\nprocesses_max = 4\nfiles_max = 32\n");
    char text[160];
    initk_limit_text(s, PROCESS_RGROUP_PASSED_MEMORY, text, sizeof text);
    CHECK(strcmp(text, "passed its memory limit (64 MiB)") == 0, "%s", text);
    initk_limit_text(s, PROCESS_RGROUP_PASSED_PROCESSES | PROCESS_RGROUP_PASSED_HANDLES, text,
                     sizeof text);
    CHECK(strcmp(text, "passed its process limit (4) and files limit (32 per process)") == 0,
          "%s", text);
    initk_limit_text(s, 7, text, sizeof text);
    CHECK(strstr(text, "memory") && strstr(text, "process limit") && strstr(text, "files"),
          "all three: %s", text);

    start(s, 0);
    initk_limit_text(s, PROCESS_RGROUP_PASSED_MEMORY, text, sizeof text);
    CHECK(initk_on_exit_because(s, EXIT_KILLED, text, 100, &st) &&
          s->run.state == INITK_WAITING && s->run.restart_count == 1,
          "ended at a limit: restarted, counted");
    CHECK(strstr(st.line[0], "passed its memory limit (64 MiB)") != NULL, "%s", st.line[0]);
    s = one("memory_max_mib = 8\nrestart = \"on-failure\"\n");
    start(s, 0);
    CHECK(initk_on_exit_because(s, 0, "passed its memory limit (8 MiB)", 100, &st) &&
          s->run.state == INITK_WAITING, "a limit is a failure even with code 0");
    s = one("memory_max_mib = 8\nrestart = never\n");
    start(s, 0);
    initk_on_exit_because(s, EXIT_KILLED, "passed its memory limit (8 MiB)", 100, &st);
    CHECK(s->run.state == INITK_FAILED, "restart = never: failed");
}

/* Audit 16 L1: a refused switch-off is tried again, then the rescue
 * console - never a machine left with every service stopped. */
static void test_power_refused(void)
{
    CHECK(initk_power_after(0, 1) == INITK_POWER_DONE, "taken");
    CHECK(initk_power_after(-EBUSY, 1) == INITK_POWER_DONE, "a save on its way already");
    CHECK(initk_power_after(-ENOMEM, 1) == INITK_POWER_AGAIN, "no thread now: again");
    CHECK(initk_power_after(-ENOMEM, INITK_POWER_TRIES - 1) == INITK_POWER_AGAIN,
          "up to the last try");
    CHECK(initk_power_after(-ENOMEM, INITK_POWER_TRIES) == INITK_POWER_RESCUE,
          "then the rescue console");
    CHECK(initk_power_after(-EINVAL, INITK_POWER_TRIES) == INITK_POWER_RESCUE, "any refusal");
}

static void test_requests(void)
{
    /* Stop. */
    struct initk_service *s = one("stop_timeout = 7\n");
    start(s, 0);
    CHECK(initk_on_stop_request(s, "stop asked for by root", 100, &st) &&
          s->run.state == INITK_STOPPING && st.action == INITK_ACTION_TERMINATE &&
          s->run.deadline_ms == 7100, "stopping, SIGKILL in 7 s");
    CHECK(strcmp(st.line[0], "svc: ready -> stopping (stop asked for by root; SIGTERM, SIGKILL "
                 "after 7 s)") == 0, "%s", st.line[0]);
    initk_on_exit(s, EXIT_KILLED, 200, &st);
    CHECK(s->run.state == INITK_STOPPED && !s->run.wanted &&
          strcmp(st.line[0], "svc: stopping -> stopped (stopped (killed))") == 0,
          "stopped: %s", st.line[0]);
    CHECK(!initk_may_start(&reg, 0, 300), "and stays so");
    /* Audit 16 L2: nothing changes now - the caller answers -EALREADY. */
    CHECK(!initk_on_stop_request(s, "stop asked for by root", 400, &st) &&
          s->run.state == INITK_STOPPED && !s->run.wanted && st.action == INITK_ACTION_NONE,
          "a stop of a stopped service changes nothing (-EALREADY)");
    s = one("restart_limit = 0\n");
    start(s, 0);
    initk_on_exit(s, 1, 10, &st);
    CHECK(s->run.state == INITK_FAILED && !initk_on_stop_request(s, "stop", 20, &st),
          "a stop of a failed service changes nothing (-EALREADY)");
    s = one("");
    start(s, 0);
    CHECK(s->run.state == INITK_READY &&
          !initk_on_start_request(s, "start asked for by root", 10, &st) &&
          s->run.state == INITK_READY && st.action == INITK_ACTION_NONE,
          "a start of a ready service changes nothing (-EALREADY)");
    s = one("ready = notify\n");
    start(s, 0);
    CHECK(s->run.state == INITK_STARTING &&
          !initk_on_start_request(s, "start asked for by root", 10, &st),
          "nor of a starting one");

    /* Stop while waiting to restart. */
    s = one("restart = always\n");
    start(s, 0);
    initk_on_exit(s, 1, 10, &st);
    initk_on_stop_request(s, "stop asked for by root", 20, &st);
    CHECK(s->run.state == INITK_STOPPED && st.action == INITK_ACTION_NONE &&
          s->run.deadline_ms == 0, "the restart is called off");
    CHECK(!initk_may_start(&reg, 0, 100000), "and never happens");

    /* A stop during a start timeout ends as stopped, not as a restart. */
    s = one("ready = notify\n");
    start(s, 0);
    initk_tick(s, 10000, &st);
    initk_on_stop_request(s, "shutdown", 10001, &st);
    CHECK(!st.changed, "already stopping");
    initk_on_exit(s, EXIT_KILLED, 10002, &st);
    CHECK(s->run.state == INITK_STOPPED, "stopped, not waiting");

    /* Restart. */
    s = one("");
    start(s, 0);
    CHECK(initk_on_restart_request(s, "restart asked for by root", 10, &st) &&
          s->run.state == INITK_STOPPING && s->run.wanted, "restart: stopping, still wanted");
    initk_on_exit(s, 0, 20, &st);
    CHECK(s->run.state == INITK_STOPPED && strstr(st.line[0], "to be started again") != NULL,
          "stopped, to start again");
    CHECK(initk_may_start(&reg, 0, 20), "it may start at once");
    CHECK(s->run.restart_count == 0, "a restart asked for is not a failure");

    /* Start after failed: afresh. */
    s = one("restart_limit = 0\n");
    start(s, 0);
    initk_on_exit(s, 1, 10, &st);
    CHECK(s->run.state == INITK_FAILED, "failed");
    CHECK(initk_on_start_request(s, "start asked for by root", 20, &st) &&
          s->run.state == INITK_STOPPED && s->run.wanted && s->run.backoff_ms == 500 &&
          s->run.restart_count == 0, "start: stopped and wanted, counts reset");
    CHECK(initk_may_start(&reg, 0, 20), "may start");

    /* Start while waiting: the pause is cut short. */
    s = one("restart = always\n");
    start(s, 0);
    initk_on_exit(s, 1, 10, &st);
    CHECK(!initk_may_start(&reg, 0, 11), "pausing");
    initk_on_start_request(s, "start asked for by root", 11, &st);
    CHECK(initk_may_start(&reg, 0, 11), "starts now");

    /* Left-out services can't be started by request. */
    fresh();
    add_with("off", "");
    initk_prepare(&reg, "service.off=off");
    CHECK(!initk_on_start_request(svc("off"), "start asked for by root", 0, &st) &&
          !svc("off")->run.wanted, "an off service stays off");
    CHECK(!initk_on_started(svc("off"), 5, 0, &st), "and can't be marked started");

    /* Spawn failures. */
    s = one("restart = always\ncritical = true\n");
    CHECK(initk_on_spawn_failed(s, -ENOENT, 0, &st) && s->run.state == INITK_FAILED &&
          st.outcome == INITK_OUTCOME_RESCUE, "program missing: failed for good, rescue");
    CHECK(strstr(st.line[0], "can't be started: not found") != NULL, "%s", st.line[0]);
    s = one("restart = always\n");
    CHECK(initk_on_spawn_failed(s, -ENOMEM, 0, &st) && s->run.state == INITK_WAITING,
          "out of memory: a failed start, tried again");
}

/* ---------------------------------------------------------- a folder -- */

static void put(const char *path, const char *text)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h >= 0) {
        file_write(h, text, strlen(text));
        handle_close(h);
    }
}

static void test_folder(void)
{
    dir_create("/tmp/initktest");
    dir_create("/tmp/initktest/sub.conf");          /* a folder: not a file */
    put("/tmp/initktest/zeta.conf", "[service]\nprogram = p\nneeds = [\"alpha\"]\n");
    put("/tmp/initktest/alpha.conf", "[service]\nprogram = p\n");
    put("/tmp/initktest/mid.conf", "[service]\nprogram = missing-prog\n");
    put("/tmp/initktest/notes.txt", "not a service");

    fresh();
    int accepted = initk_load_dir(&reg, "/tmp/initktest");
    CHECK(accepted == 2, "two accepted: %d", accepted);
    CHECK(reg.count == 3 && strcmp(reg.services[0].name, "alpha") == 0 &&
          strcmp(reg.services[1].name, "mid") == 0 && strcmp(reg.services[2].name, "zeta") == 0,
          "read in name order");
    CHECK(problem("mid.conf", 2, "not in /bin"), "mid refused");
    initk_prepare(&reg, "");
    CHECK(svc("zeta")->exclusion == INITK_INCLUDED, "zeta needs alpha: fine");

    fresh();
    CHECK(initk_load_dir(&reg, "/tmp/initktest/nothing-here") < 0 &&
          problem("/tmp/initktest/nothing-here", 0, "can't open the folder"), "no folder");
    dir_create("/tmp/initktest/empty");
    fresh();
    CHECK(initk_load_dir(&reg, "/tmp/initktest/empty") == 0 &&
          problem("/tmp/initktest/empty", 0, "no service files"), "an empty folder");

    file_delete("/tmp/initktest/zeta.conf");
    file_delete("/tmp/initktest/alpha.conf");
    file_delete("/tmp/initktest/mid.conf");
    file_delete("/tmp/initktest/notes.txt");
    dir_delete("/tmp/initktest/sub.conf");
    dir_delete("/tmp/initktest/empty");
    dir_delete("/tmp/initktest");
}

/* ------------------------------------- root's list of boot choices -- */

/* A system like the real one: the account and the session service, a
 * critical one, the protected one, one the account service needs, and
 * two ordinary ones - one of which another needs. */
static void boot_system(const char *list)
{
    fresh();
    add_with("acct", "role = \"accounts\"\nneeds = [\"base\"]\n");
    add_with("base", "");
    add_with("sess", "role = \"session\"\n");
    add_with("crit", "critical = true\n");
    add("securityk.conf", "[service]\nprogram = \"securityk\"\nprotected = true\n");
    add_with("net", "");
    add_with("web", "needs = [\"net\"]\n");
    add_with("extra", "");
    initk_set_overrides(&reg, "services.conf", list, list != NULL ? strlen(list) : 0);
    initk_prepare(&reg, "");
}

static void test_overrides(void)
{
    /* No list: everything starts; what the system needs is marked. */
    boot_system(NULL);
    CHECK(reg.problem_count == 0, "no list, no problem");
    CHECK(svc("net")->exclusion == INITK_INCLUDED && !svc("net")->boot_off, "net starts");
    CHECK(svc("acct")->required && svc("sess")->required && svc("crit")->required &&
          svc("securityk")->required, "the core services are required");
    CHECK(svc("base")->required && strstr(svc("base")->required_why, "acct") != NULL,
          "what a required service needs is required: %s", svc("base")->required_why);
    CHECK(!svc("net")->required && !svc("web")->required && !svc("extra")->required,
          "the others are not");

    /* Turned off: left out (stopped, not failed), and whoever needs it
     * too; `true` changes nothing. */
    boot_system("# root's list\n[boot]\nnet = false\nextra = true\n");
    CHECK(reg.problem_count == 0, "a good list, no problem");
    if (reg.problem_count != 0)
        show_problems();
    CHECK(svc("net")->exclusion == INITK_DISABLED && svc("net")->boot_off &&
          svc("net")->run.state == INITK_STOPPED && !svc("net")->run.wanted,
          "net is turned off at boot");
    CHECK(strstr(svc("net")->excluded_why, "turned off at boot by root") != NULL,
          "with the reason: %s", svc("net")->excluded_why);
    CHECK(svc("web")->exclusion == INITK_NEEDS_DISABLED && svc("web")->run.state == INITK_STOPPED,
          "web needs it: left out too");
    CHECK(svc("extra")->exclusion == INITK_INCLUDED && !svc("extra")->boot_off,
          "extra = true: it starts");
    CHECK(initk_outcome(&reg) == INITK_OUTCOME_NONE, "nothing failed");

    /* What the system needs can't be turned off, by name or by needing:
     * a warning, and it starts. */
    boot_system("[boot]\nacct = false\nsess = no\ncrit = false\nsecurityk = false\nbase = false\n");
    CHECK(svc("acct")->exclusion == INITK_INCLUDED && svc("sess")->exclusion == INITK_INCLUDED &&
          svc("crit")->exclusion == INITK_INCLUDED && svc("securityk")->exclusion == INITK_INCLUDED &&
          svc("base")->exclusion == INITK_INCLUDED, "the required ones start all the same");
    CHECK(problem("services.conf", 2, "acct can't be turned off at boot") &&
          problem("services.conf", 3, "nobody could log in") &&
          problem("services.conf", 4, "critical") && problem("services.conf", 5, "protected") &&
          problem("services.conf", 6, "acct needs it"), "each refusal is a warning");
    CHECK(initk_error_count(&reg) == 0, "warnings, not errors");
    char why[INIT_LOG_LINE_MAX];
    CHECK(!initk_core_missing(&reg, (int)reg.count, "/res/services", why, sizeof why),
          "the system can still be logged in to");

    /* A broken list: every bad line a warning, skipped; the good ones count. */
    boot_system("netk\n"                         /* 1: not a line */
                "nosection = false\n"            /* 2: above [boot] */
                "[boot]\n"
                "ghost = false\n"                /* 4: no such service */
                "net = \"off\"\n"                /* 5: a string, not true/false */
                "web = 3\n"                      /* 6: a number */
                "extra = false\n"                /* 7: fine */
                "[other]\n"                      /* 8: not a section of this file */
                "net = false\n"                  /* 9: in [other]: skipped */
                "[boot\n");                      /* 10: broken */
    CHECK(problem("services.conf", 1, "skipped") && problem("services.conf", 2, "above [boot]") &&
          problem("services.conf", 4, "no service 'ghost'") &&
          problem("services.conf", 5, "true (it starts at boot) or false") &&
          problem("services.conf", 6, "true (it starts at boot) or false") &&
          problem("services.conf", 8, "[other] is not a section") &&
          problem("services.conf", 10, "skipped"), "each mistake is reported with its line");
    if (initk_error_count(&reg) != 0)
        show_problems();
    CHECK(initk_error_count(&reg) == 0, "and only as a warning");
    CHECK(svc("net")->exclusion == INITK_INCLUDED && svc("web")->exclusion == INITK_INCLUDED,
          "the bad lines change nothing");
    CHECK(svc("extra")->exclusion == INITK_DISABLED, "the good line counts");

    /* Not text at all, or empty: ignored, everything starts. */
    static const char binary[] = "[boot]\nnet = false\n\0garbage";
    fresh();
    add_with("net", "");
    initk_set_overrides(&reg, "services.conf", binary, sizeof binary);
    initk_prepare(&reg, "");
    CHECK(svc("net")->exclusion == INITK_INCLUDED && problem("services.conf", 0, "0 byte"),
          "a binary list is ignored with a warning");
    boot_system("");
    CHECK(reg.problem_count == 0 && svc("net")->exclusion == INITK_INCLUDED, "an empty list");
    /* The last line about a service counts; a boot option stays the reason. */
    boot_system("[boot]\nnet = false\nnet = true\nextra = false\n");
    CHECK(svc("net")->exclusion == INITK_INCLUDED && svc("extra")->boot_off, "the last line");

    /* Read from a file: a missing one is no problem; a folder is a warning. */
    fresh();
    add_with("net", "");
    CHECK(initk_load_overrides(&reg, "/tmp/initk-no-such-list.conf") == -ENOENT &&
          reg.problem_count == 0, "no list");
    CHECK(initk_load_overrides(&reg, "/tmp") < 0 && reg.overrides == NULL &&
          problem("/tmp", 0, "ignored"), "a folder is not a list: %zu", reg.problem_count);

    /* The list comes into reach after the boot (the encrypted homes
     * opened): read again, what it turns off - and what needs that - is
     * marked left out; what the system needs never is. */
    boot_system(NULL);
    static const char later[] = "[boot]\nnet = false\ncrit = false\nbase = false\nghost = false\n";
    initk_set_overrides(&reg, "services.conf", later, sizeof later - 1);
    initk_reread_overrides(&reg);
    CHECK(svc("net")->exclusion == INITK_DISABLED && svc("net")->boot_off, "net is now off");
    CHECK(svc("web")->exclusion == INITK_NEEDS_DISABLED, "web needs it: off too");
    CHECK(svc("crit")->exclusion == INITK_INCLUDED && svc("base")->exclusion == INITK_INCLUDED &&
          svc("acct")->exclusion == INITK_INCLUDED, "what the system needs stays");
    CHECK(svc("extra")->exclusion == INITK_INCLUDED, "the rest stays");
    CHECK(problem("services.conf", 3, "crit can't be turned off") &&
          problem("services.conf", 4, "acct needs it") &&
          problem("services.conf", 5, "no service 'ghost'"), "the same warnings as at boot");
    /* K1432: both now left out and both still running - the one that
     * needs the other is stopped first, whatever its exclusion (the plain
     * may_stop skips services left out, so both would go at once). */
    svc("net")->run.state = INITK_READY;
    svc("web")->run.state = INITK_READY;
    CHECK(!initk_may_stop_leaving(&reg, (size_t)(svc("net") - reg.services)),
          "net waits: web, left out too, still needs it");
    CHECK(initk_may_stop_leaving(&reg, (size_t)(svc("web") - reg.services)), "web goes first");
    svc("web")->run.state = INITK_STOPPING;
    CHECK(!initk_may_stop_leaving(&reg, (size_t)(svc("net") - reg.services)),
          "net waits while web is ending");
    svc("web")->run.state = INITK_STOPPED;
    CHECK(initk_may_stop_leaving(&reg, (size_t)(svc("net") - reg.services)), "then net");
    svc("net")->run.state = INITK_STOPPED;
    CHECK(!initk_may_stop_leaving(&reg, (size_t)(svc("net") - reg.services)),
          "nothing to stop once stopped");
    /* And nothing is turned back on by a later read. */
    initk_set_overrides(&reg, "services.conf", "", 0);
    initk_reread_overrides(&reg);
    CHECK(svc("net")->exclusion == INITK_DISABLED, "never back on by a read");

    /* Where the list is kept, so whether a change lasts. */
    CHECK(initk_boot_list_kind(true, "sata0p1", false) == INIT_BOOT_LIST_DISK, "a disk");
    CHECK(initk_boot_list_kind(true, "crypt0", false) == INIT_BOOT_LIST_ENCRYPTED,
          "the encrypted homes");
    CHECK(initk_boot_list_kind(true, "", true) == INIT_BOOT_LIST_MEMORY, "homes in memory");
    CHECK(initk_boot_list_kind(true, "", false) == INIT_BOOT_LIST_LOCKED,
          "in memory until the encrypted homes open");
    CHECK(initk_boot_list_kind(false, "", true) == INIT_BOOT_LIST_MEMORY, "nothing to ask");
}

int initk_selftest(void)
{
    printf("initk self-test\n");
    test_full_file();
    test_defaults();
    test_names();
    test_rules();
    test_limit();
    test_graph();
    test_order();
    test_format();
    test_ready_kinds();
    test_restart_kinds();
    test_backoff();
    test_requests();
    test_power_refused();
    test_watchdog();
    test_limits();
    test_folder();
    test_overrides();
    printf("  %d checks, %d failed\n", checks, failed);
    return failed == 0 ? 0 : 1;
}

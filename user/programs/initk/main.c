/*
 * main.c - the initk program's command line (initk.h says what initk is).
 *
 *   initk --selftest     run the self-test (selftest.c): exit 0 if every
 *                        check passed, 1 otherwise
 *   initk --check DIR    read and check every service file in DIR, print
 *                        each service with its settings, every problem,
 *                        and the order a boot would start them in (and a
 *                        shutdown stop them in): exit 0 if there is no
 *                        problem at all, 1 otherwise. A warning counts:
 *                        a file is only fine when nothing needs saying.
 *
 * Anything else is a usage error (exit 2).
 *
 * For the kernel tests (src/proc/initk_run_test.c), process 1 only:
 *   initk --test DIR     run the services in DIR; at a power request, stop
 *                        them all in order, then exit 0 instead of
 *                        switching off.
 *
 * Without arguments initk is process 1: the kernel starts it at the end
 * of the boot and it runs the services (SERVICES.md section 2; loop.c).
 * Started by anyone else that way, it says so and exits 2.
 */
#include "initk.h"

/* Big (every service's settings and run state): not on the stack. */
static struct initk_registry registry;

static int usage(void)
{
    printf("usage: initk --selftest       check initk's own logic\n"
           "       initk --check DIR      check the service files in DIR (e.g. %s)\n",
           INITK_SERVICES_DIR);
    return 2;
}

static void print_names(const char (*names)[INITK_NAME_SIZE], uint32_t count)
{
    if (count == 0) {
        printf("(none)\n");
        return;
    }
    for (uint32_t k = 0; k < count; k++)
        printf("%s%s", k ? ", " : "", names[k]);
    printf("\n");
}

static void print_service(const struct initk_service *s)
{
    printf("%s  (%s)\n", s->name, s->file);
    printf("    description     %s\n", s->description[0] ? s->description : "(none)");
    printf("    program         %s\n", s->program[0] ? s->program : "(none)");
    printf("    arguments       ");
    if (s->argument_count == 0)
        printf("(none)");
    for (uint32_t a = 0; a < s->argument_count; a++)
        printf("%s\"%s\"", a ? " " : "", s->argument_text + s->argument_offset[a]);
    printf("\n");
    printf("    user            %s\n", s->user);
    printf("    needs           ");
    print_names(s->needs, s->need_count);
    printf("    after           ");
    print_names(s->after, s->after_count);
    printf("    critical        %s\n",
           !s->critical_known ? "unknown (its line is broken)" : s->critical ? "yes" : "no");
    printf("    restart         %s, at most %u restarts within %u s\n",
           initk_restart_name(s->restart), s->restart_limit, s->restart_window_s);
    printf("    ready           %s", initk_ready_name(s->ready));
    if (s->ready == INITK_READY_NOTIFY)
        printf(", within %u s", s->start_timeout_s);
    printf("\n");
    printf("    stop_timeout    %u s\n", s->stop_timeout_s);
    printf("    protected       %s\n", s->protect ? "yes" :
           s->protect_requested ? "asked for, not honoured" : "no");
    printf("    role            %s\n", s->role == INITK_ROLE_NONE ? "(none)"
                                                                 : initk_role_name(s->role));
    if (s->required)
        printf("    turned off      never: %s\n", s->required_why);
    if (s->exclusion == INITK_INCLUDED)
        printf("    starts          yes\n");
    else
        printf("    starts          NO: %s\n", s->excluded_why);
}

static void print_waves(const struct initk_registry *r, const unsigned *wave, unsigned waves)
{
    if (waves == 0)
        printf("    (nothing)\n");
    for (unsigned w = 1; w <= waves; w++) {
        printf("    %u. ", w);
        bool first = true;
        for (size_t i = 0; i < r->count; i++) {
            if (wave[i] == w) {
                printf("%s%s", first ? "" : ", ", r->services[i].name);
                first = false;
            }
        }
        printf("\n");
    }
}

static int check(const char *dir)
{
    struct initk_registry *r = &registry;
    initk_registry_init(r, &initk_system_checks);
    initk_load_dir(r, dir);
    initk_prepare(r, "");

    printf("Service files in %s: %zu\n\n", dir, r->count);
    for (size_t i = 0; i < r->count; i++) {
        print_service(&r->services[i]);
        printf("\n");
    }

    if (r->problem_count > 0 || r->problems_dropped > 0) {
        printf("Problems:\n");
        for (size_t k = 0; k < r->problem_count; k++) {
            const struct initk_problem *p = &r->problems[k];
            const char *kind = p->severity == INITK_ERROR ? "error" : "warning";
            if (p->file[0] == '\0')
                printf("    %s: %s\n", kind, p->message);
            else if (p->line == 0)
                printf("    %s: %s: %s\n", p->file, kind, p->message);
            else
                printf("    %s, line %u: %s: %s\n", p->file, p->line, kind, p->message);
        }
        if (r->problems_dropped > 0)
            printf("    ... and %zu more\n", r->problems_dropped);
        printf("\n");
    }

    unsigned wave[INITK_SERVICES_MAX];
    unsigned waves = initk_start_waves(r, wave);
    printf("Start order (services on one line don't wait for each other):\n");
    print_waves(r, wave, waves);
    /* Every included service must get a wave, or the loop would wait for
     * it forever: graph.c makes sure of that, and this says if not. */
    size_t stuck = 0;
    for (size_t i = 0; i < r->count; i++) {
        if (r->services[i].exclusion == INITK_INCLUDED && wave[i] == 0) {
            printf("    NEVER STARTS: %s\n", r->services[i].name);
            stuck++;
        }
    }
    waves = initk_stop_waves(r, wave);
    printf("Stop order at shutdown:\n");
    print_waves(r, wave, waves);

    size_t problems = r->problem_count + r->problems_dropped + stuck;
    printf("\n%zu service file(s), %zu problem(s) (%zu error(s)).\n", r->count,
           r->problem_count + r->problems_dropped, initk_error_count(r));
    return problems == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return initk_selftest();
    if (argc == 3 && strcmp(argv[1], "--check") == 0)
        return check(argv[2]);
    bool test = argc == 3 && strcmp(argv[1], "--test") == 0;
    if (argc == 1 || test) {
        /* Process 1 (loop.c). Anyone else is told so: the kernel refuses
         * SYS_INIT to every other process. */
        char probe[2];
        if (init_boot_options(probe, sizeof probe) == -EPERM) {
            printf("initk: only process 1 runs the services; use --check or --selftest\n");
            return 2;
        }
        return initk_process_one(test ? argv[2] : INITK_SERVICES_DIR, test);
    }
    return usage();
}

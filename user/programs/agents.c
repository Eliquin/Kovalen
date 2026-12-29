/*
 * agents - see, limit, pause and stop the agents that act for a person
 * (G8; docs/AGENTS.md is the model, abi/agent.h the kernel's contract).
 *
 *   agents                              the agents you may see (root: all)
 *   agents make NAME [ACCOUNT]          a new agent acting for you (root:
 *                                       for ACCOUNT), with no right at all
 *   agents grant NAME GRANT             give it one right:
 *                                         read PATH [for 30m]
 *                                         write PATH [for 2h]
 *                                         net tcp to 10.0.0.0/8 port 443
 *   agents grants NAME                  its grants, with their numbers
 *   agents revoke NAME NUMBER           take one back - at once: what its
 *                                       programs have open there is closed
 *   agents start NAME PROGRAM [ARGS]    run a program as it (in its first
 *                                       folder, if it has one)
 *   agents pause NAME / resume NAME     hold its programs / let them go on
 *   agents stop NAME                    end every program it runs
 *   agents remove NAME                  stop it, and forget it
 *   agents records NAME [COUNT]         what it did and was refused
 *   agents self                         whether this program is an agent
 *   agents ask "GRANT" "REASON"         (run as an agent) ask the person for
 *                                       one right; waits for the answer:
 *                                       exit 0 granted, 1 not
 *   agents questions                    the questions your agents asked
 *   agents answer ID allow [for N(s|m|h|d)] / agents answer ID deny
 *   agents report                       every agent and grant you may see,
 *                                       as versioned key=value lines (for
 *                                       programs and agents)
 *
 * Root and the agent's owner may change an agent; an agent may change
 * nothing (not even itself) - the kernel decides that, not this program.
 */
#include "kovalen.h"
#include "security.h"
#include "lib/time.h"

static struct agent_info infos[AGENTS_MAX];
static struct agent_grant grants[AGENT_GRANTS_MAX];
static struct agent_record records[AGENT_RECORDS_KEPT];

/* What an error means here, in words. */
static void explain(const char *what, long err)
{
    if (err == -EPERM)
        printf("agents %s: only root or the agent's owner may (and an agent may not)\n", what);
    else if (err == -ESRCH)
        printf("agents %s: no such agent ('agents' lists them)\n", what);
    else if (err == -EEXIST)
        printf("agents %s: already there\n", what);
    else if (err == -ENOSPC)
        printf("agents %s: no room (%d agents, %d grants each at most)\n", what, AGENTS_MAX,
               AGENT_GRANTS_MAX);
    else
        printf("agents %s: %s\n", what, error_name((int)err));
}

/* The id of the agent called `name` (0: none, said). */
static uint32_t find(const char *name, const char *what)
{
    long n = agent_list(infos, AGENTS_MAX);
    if (n < 0) {
        explain(what, n);
        return 0;
    }
    for (long i = 0; i < n && i < AGENTS_MAX; i++)
        if (strcmp(infos[i].name, name) == 0)
            return infos[i].id;
    printf("agents %s: no agent '%s' you may see ('agents' lists them)\n", what, name);
    return 0;
}

static int show_list(void)
{
    long n = agent_list(infos, AGENTS_MAX);
    if (n < 0) {
        explain("", n);
        return 1;
    }
    if (n == 0) {
        printf("No agents. 'agents make NAME' makes one, with no right at all.\n");
        return 0;
    }
    printf("%-20s %-8s %6s %9s %7s %9s %8s\n", "AGENT", "STATE", "OWNER", "PROGRAMS", "GRANTS",
           "RECORDS", "REFUSED");
    for (long i = 0; i < n && i < AGENTS_MAX; i++) {
        const struct agent_info *a = &infos[i];
        printf("%-20s %-8s %6u %9u %7u %9lu %8lu\n", a->name, agent_state_name(a->state), a->owner_uid,
               a->processes, a->grants, (unsigned long)a->records, (unsigned long)a->refusals);
    }
    return 0;
}

static int show_grants(uint32_t id, const char *name)
{
    long n = agent_grants(id, grants, AGENT_GRANTS_MAX);
    if (n < 0) {
        explain("grants", n);
        return 1;
    }
    if (n == 0)
        printf("%s has no grant: no file but the system's, no network.\n", name);
    uint64_t now = uptime_ms();
    for (long i = 0; i < n && i < AGENT_GRANTS_MAX; i++) {
        char text[AGENT_GRANT_TEXT_MAX];
        agent_grant_format(&grants[i], text, sizeof text);
        printf("#%-3u %s", grants[i].id, text);
        if (grants[i].expires_ms != 0)
            printf("  (ends in %lu s)", (unsigned long)(grants[i].expires_ms > now
                                                       ? (grants[i].expires_ms - now) / 1000 : 0));
        printf("  used %lu time(s)\n", (unsigned long)grants[i].uses);
    }
    return 0;
}

static int show_records(uint32_t id, long count)
{
    long n = agent_records(id, records, AGENT_RECORDS_KEPT, 0);
    if (n < 0) {
        explain("records", n);
        return 1;
    }
    for (long i = n > count ? n - count : 0; i < n; i++) {
        const struct agent_record *r = &records[i];
        char when[TIME_STRING_SIZE] = "(no clock)";
        if (r->time != 0) {
            struct date_time dt;
            time_from_unix(r->time, &dt);
            time_format(&dt, when);
        }
        /* Version 2 records say the rule as a code too (K889). */
        char rule[40] = "";
        if (r->version >= 2 && r->rule != AGENT_RULE_NONE)
            snprintf(rule, sizeof rule, " (rule %s)", agent_rule_name(r->rule));
        printf("%s #%lu %-8s pid %-4ld %s%s%s%s%s\n", when, (unsigned long)r->seq,
               agent_record_kind_name(r->kind), (long)r->pid, r->target, r->target[0] ? ": " : "", r->detail,
               rule, r->result < 0 ? " [refused]" : "");
    }
    if (n == 0)
        printf("(no records in memory)\n");
    struct security_status s;
    if (security_status(&s) == 0 && (s.flags & SECURITY_STATUS_STORE))
        printf("All of them: %s/agent-UID-NAME.log\n", s.store);
    return 0;
}

/* Every agent and its grants as lines a program can read: "agents v1",
 * then per agent "agent v1 key=value...", per grant "grant v1 ...".
 * Fields are only ever added at the end of a line. */
static int report(void)
{
    long n = agent_list(infos, AGENTS_MAX);
    if (n < 0) {
        explain("report", n);
        return 1;
    }
    printf("agents v%u count=%ld\n", AGENT_INFO_VERSION, n);
    for (long i = 0; i < n && i < AGENTS_MAX; i++) {
        const struct agent_info *a = &infos[i];
        printf("agent v%u id=%u name=%s owner=%u state=%s processes=%u grants=%u records=%lu "
               "lost=%lu refused=%lu created=%ld\n", a->version, a->id, a->name, a->owner_uid,
               agent_state_name(a->state), a->processes, a->grants, (unsigned long)a->records,
               (unsigned long)a->records_lost, (unsigned long)a->refusals, (long)a->created);
        long g = agent_grants(a->id, grants, AGENT_GRANTS_MAX);
        for (long j = 0; j < g && j < AGENT_GRANTS_MAX; j++) {
            char text[AGENT_GRANT_TEXT_MAX];
            agent_grant_format(&grants[j], text, sizeof text);
            printf("grant v%u agent=%u id=%u expires_ms=%lu uses=%lu text=%s\n",
                   grants[j].version, a->id, grants[j].id, (unsigned long)grants[j].expires_ms,
                   (unsigned long)grants[j].uses, text);
        }
    }
    return 0;
}

static int start(uint32_t id, int argc, char **argv)
{
    /* Its first folder grant is where it starts: relative paths then mean
     * something it may reach. */
    const char *cwd = NULL;
    long n = agent_grants(id, grants, AGENT_GRANTS_MAX);
    for (long i = 0; i < n && i < AGENT_GRANTS_MAX && cwd == NULL; i++)
        if (grants[i].kind == AGENT_GRANT_FOLDER)
            cwd = grants[i].path;
    struct agent_spawn s = { argv[0], (const char *const *)argv, (uint64_t)argc, cwd };
    int64_t pid = agent_spawn(id, &s);
    if (pid < 0) {
        explain("start", pid);
        return 1;
    }
    printf("Started %s as the agent (process %ld)%s%s.\n", argv[0], (long)pid,
           cwd ? ", in " : "", cwd ? cwd : "");
    return 0;
}

static struct agent_question questions[AGENTS_MAX];
static int usage(void);
static bool number(const char *s, long max, long *out);

/* "for 1h" / "for 30m" / "" -> seconds (0: until taken back). */
static bool parse_for(int argc, char **argv, uint32_t *out)
{
    *out = 0;
    if (argc == 0)
        return true;
    if (argc != 2 || strcmp(argv[0], "for") != 0)
        return false;
    const char *p = argv[1];
    return agent_take_duration(&p, out) && *p == '\0' && *out > 0;
}

static void show_question(const struct agent_question *q)
{
    char text[AGENT_GRANT_TEXT_MAX];
    agent_grant_format(&q->grant, text, sizeof text);
    printf("#%u  %s asks: %s\n     its reason: \"%s\"\n     %s%s%s\n", q->id, q->agent_name,
           text, q->reason, agent_question_state_name(q->state), q->detail[0] ? ": " : "",
           q->detail);
}

static int show_questions(void)
{
    long n = agent_questions(questions, AGENTS_MAX);
    if (n < 0) {
        explain("questions", n);
        return 1;
    }
    if (n == 0)
        printf("No questions from agents.\n");
    for (long i = 0; i < n && i < AGENTS_MAX; i++)
        show_question(&questions[i]);
    return 0;
}

/* Run as an agent: ask, then wait for the answer (or the question's
 * end), saying what happened. */
static int ask(const char *grant_text, const char *reason)
{
    static struct agent_ask a;
    memset(&a, 0, sizeof a);
    a.version = AGENT_ASK_VERSION;
    if (!agent_grant_parse(grant_text, &a.grant)) {
        printf("agents ask: not a grant: '%s'\n", grant_text);
        return 2;
    }
    strlcpy(a.reason, reason, sizeof a.reason);
    if (!agent_reason_ok(a.reason)) {
        printf("agents ask: give a reason, in one line\n");
        return 2;
    }
    int64_t id = agent_ask(&a);
    if (id == -EPERM) {
        printf("agents ask: only an agent asks for itself (this program is not one)\n");
        return 1;
    }
    if (id == -EBUSY) {
        printf("agents ask: a question is waiting for an answer already\n");
        return 1;
    }
    if (id == -EAGAIN) {
        printf("agents ask: the person said no a moment ago; wait %u s before asking again\n",
               AGENT_ASK_QUIET_MS / 1000);
        return 1;
    }
    if (id < 0) {
        explain("ask", id);
        return 1;
    }
    printf("Asked the person (question #%ld); waiting for the answer...\n", (long)id);
    uint64_t until = uptime_ms() + AGENT_ASK_WAIT_MS + 5000;
    while (uptime_ms() < until) {
        long n = agent_questions(questions, AGENTS_MAX);
        for (long i = 0; i < n && i < AGENTS_MAX; i++) {
            const struct agent_question *q = &questions[i];
            if (q->id != (uint32_t)id || q->state == AGENT_QUESTION_WAITING)
                continue;
            if (q->state == AGENT_QUESTION_GRANTED) {
                printf("Granted (grant #%u).\n", q->grant_id);
                return 0;
            }
            printf("Not granted: %s.\n", q->detail[0] ? q->detail
                                                       : agent_question_state_name(q->state));
            return 1;
        }
        if (n < 0) {
            explain("ask", n);
            return 1;
        }
        sleep_ms(250);
    }
    printf("Not granted: no answer came.\n");
    return 1;
}

static int answer(int argc, char **argv)
{
    long qid;
    if (argc < 2 || !number(argv[0], 0x7fffffff, &qid))
        return usage();
    uint32_t how, duration = 0;
    if (strcmp(argv[1], "allow") == 0 && parse_for(argc - 2, argv + 2, &duration))
        how = AGENT_ANSWER_ALLOW;
    else if (strcmp(argv[1], "deny") == 0 && argc == 2)
        how = AGENT_ANSWER_DENY;
    else
        return usage();
    int64_t r = agent_answer((uint32_t)qid, how, duration);
    if (r == -ENOENT) {
        printf("agents answer: no question #%ld ('agents questions')\n", qid);
        return 1;
    }
    if (r == -EALREADY) {
        printf("agents answer: question #%ld is not waiting any more\n", qid);
        return 1;
    }
    if (r < 0) {
        explain("answer", r);
        return 1;
    }
    if (how == AGENT_ANSWER_ALLOW)
        printf("Allowed: grant #%ld given.\n", (long)r);
    else
        printf("Denied.\n");
    return 0;
}

static int usage(void)
{
    printf("Usage: agents [make NAME [ACCOUNT] | grant NAME GRANT | grants NAME |\n"
           "               revoke NAME NUMBER | start NAME PROGRAM [ARGS] | pause NAME |\n"
           "               resume NAME | stop NAME | remove NAME | records NAME [COUNT] |\n"
           "               self | report | ask \"GRANT\" \"REASON\" | questions |\n"
           "               answer ID allow [for N(s|m|h|d)] | answer ID deny]\n"
           "GRANT: read PATH | write PATH | net [tcp|udp|any] to ADDRESS[/BITS]|any\n"
           "       [port N[-M]] - each may end with 'for N(s|m|h|d)'\n");
    return 2;
}

static bool number(const char *s, long max, long *out)
{
    long v = 0;
    if (*s == '\0')
        return false;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || v > max / 10)
            return false;
        v = v * 10 + (*s - '0');
    }
    if (v > max)
        return false;
    *out = v;
    return true;
}

int main(int argc, char **argv)
{
    if (argc == 1)
        return show_list();
    const char *what = argv[1];
    if (strcmp(what, "self") == 0 && argc == 2) {
        struct agent_info me;
        int err = agent_self(&me);
        if (err == -ENOENT) {
            printf("This program is not an agent.\n");
            return 1;
        }
        if (err < 0) {
            explain("self", err);
            return 1;
        }
        printf("This program runs as agent %s (id %u), for uid %u.\n", me.name, me.id,
               me.owner_uid);
        return 0;
    }
    if (strcmp(what, "report") == 0 && argc == 2)
        return report();
    if (strcmp(what, "questions") == 0 && argc == 2)
        return show_questions();
    if (strcmp(what, "ask") == 0)
        return argc == 4 ? ask(argv[2], argv[3]) : usage();
    if (strcmp(what, "answer") == 0)
        return answer(argc - 2, argv + 2);
    if (strcmp(what, "make") == 0 && (argc == 3 || argc == 4)) {
        uint32_t owner = AGENT_OWNER_SELF;
        if (argc == 4) {
            static struct account_entry accounts[ACCOUNT_LIST_MAX];
            long n = account_list(accounts, ACCOUNT_LIST_MAX);
            bool found = false;
            for (long i = 0; i < n && i < ACCOUNT_LIST_MAX && !found; i++)
                if (strcmp(accounts[i].name, argv[3]) == 0) {
                    owner = accounts[i].uid;
                    found = true;
                }
            if (!found) {
                printf("agents make: no account '%s'\n", argv[3]);
                return 1;
            }
        }
        if (!agent_name_ok(argv[2])) {
            printf("agents make: a name is 1-%d of a-z, 0-9, '-', '_' (not first)\n",
                   AGENT_NAME_MAX - 1);
            return 1;
        }
        int64_t id = agent_create(argv[2], owner);
        if (id < 0) {
            explain("make", id);
            return 1;
        }
        printf("Agent %s made (id %ld). It has no right yet: 'agents grant %s ...'.\n", argv[2],
               (long)id, argv[2]);
        return 0;
    }
    if (argc < 3)
        return usage();
    uint32_t id = find(argv[2], what);
    if (id == 0)
        return 1;
    if (strcmp(what, "grant") == 0 && argc >= 4) {
        char text[AGENT_GRANT_TEXT_MAX];
        size_t used = 0;
        for (int i = 3; i < argc; i++) {
            int n = snprintf(text + used, sizeof text - used, "%s%s", i > 3 ? " " : "", argv[i]);
            if (n < 0 || (size_t)n >= sizeof text - used) {
                printf("agents grant: too long\n");
                return 1;
            }
            used += (size_t)n;
        }
        struct agent_grant g;
        if (!agent_grant_parse(text, &g)) {
            printf("agents grant: not a grant: '%s'\n", text);
            return usage();
        }
        int64_t gid = agent_grant(id, &g);
        if (gid < 0) {
            explain("grant", gid);
            return 1;
        }
        printf("Grant #%ld given to %s.\n", (long)gid, argv[2]);
        return 0;
    }
    if (strcmp(what, "grants") == 0 && argc == 3)
        return show_grants(id, argv[2]);
    if (strcmp(what, "revoke") == 0 && argc == 4) {
        long gid;
        if (!number(argv[3], 0x7fffffff, &gid))
            return usage();
        int err = agent_revoke(id, (uint32_t)gid);
        if (err == -ENOENT) {
            printf("agents revoke: %s has no grant #%ld ('agents grants %s')\n", argv[2], gid,
                   argv[2]);
            return 1;
        }
        if (err < 0) {
            explain("revoke", err);
            return 1;
        }
        printf("Grant #%ld taken back from %s.\n", gid, argv[2]);
        return 0;
    }
    if (strcmp(what, "start") == 0 && argc >= 4)
        return start(id, argc - 3, argv + 3);
    if ((strcmp(what, "pause") == 0 || strcmp(what, "resume") == 0) && argc == 3) {
        bool pause = what[0] == 'p';
        int err = pause ? agent_pause(id) : agent_resume(id);
        if (err == -EALREADY) {
            printf("agents %s: %s is %s already\n", what, argv[2], pause ? "paused" : "running");
            return 1;
        }
        if (err < 0) {
            explain(what, err);
            return 1;
        }
        printf("%s %s.\n", argv[2], pause ? "paused: its programs are held" : "resumed");
        return 0;
    }
    if (strcmp(what, "stop") == 0 && argc == 3) {
        long n = agent_stop(id);
        if (n < 0) {
            explain("stop", n);
            return 1;
        }
        printf("%s stopped: %ld program(s) ended.\n", argv[2], n);
        return 0;
    }
    if (strcmp(what, "remove") == 0 && argc == 3) {
        int err = agent_remove(id);
        if (err < 0) {
            explain("remove", err);
            return 1;
        }
        printf("%s removed. Its records stay in its log file.\n", argv[2]);
        return 0;
    }
    if (strcmp(what, "records") == 0 && argc <= 4) {
        long count = 20;
        if (argc == 4 && !number(argv[3], AGENT_RECORDS_KEPT, &count))
            return usage();
        return show_records(id, count);
    }
    return usage();
}

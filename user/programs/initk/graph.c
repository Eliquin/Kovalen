/*
 * graph.c - the services as a graph: who waits for whom (docs/SERVICES.md
 * sections 4 and 5; initk.h says how the parts fit together).
 *
 * Two kinds of edges, both meaning "this one waits for that one":
 *   needs   that one must be READY before this one starts (and this one
 *           can't start at all if that one can't);
 *   after   only the order: if both are starting, this one waits until
 *           that one has finished starting. If that one isn't going to
 *           start, `after` asks for nothing. At shutdown it is reversed
 *           like `needs`: this one stops before that one.
 *
 * PREPARING (initk_prepare), in this order, each step for a reason:
 *   1. Names to indices. A name that is no service refuses the file (a
 *      typo must not quietly drop a dependency).
 *   2. At most one session service (role = "session"): with two, which
 *      one is meant is a guess, so both are refused.
 *   3. Boot options. `service.<name>=off` wins over everything, a broken
 *      file included: it is how the owner gets past a broken service at
 *      the boot menu, so a service turned off never fails the boot (its
 *      problems are still reported) - except the account or the session
 *      service: without either nobody can log in, and the boot goes to
 *      the rescue console instead (initk_core_missing, policy.c).
 *   3b. Root's list of services turned off at boot (K148, initk.h): the
 *      same as a boot option, from a file, so it lasts - except for a
 *      service the system needs (find_required), which the list can't
 *      turn off. A broken list never stops the boot: every mistake in it
 *      is a warning and that line is skipped.
 *   4. Cycles, among the services still in, over needs and after: in a
 *      cycle every member waits for itself, so none of them starts, and
 *      the cycle is reported with its members and edges. Done after the
 *      boot options, so that turning one member off also breaks it.
 *   5. Whoever needs a service that is out is out too - "broken" if what
 *      it needs is broken, "off" if it is only off - and so on, until
 *      nothing changes.
 *
 * DECIDING (while the system runs) reads only the services' run states,
 * so the same functions decide for the real event loop and for the
 * simulated boot and shutdown that `initk --check` prints.
 */
#include "initk.h"
#include "lib/settings_internal.h"
#include "abi/init.h"

#define N INITK_SERVICES_MAX

static bool included(const struct initk_registry *r, size_t i)
{
    return r->services[i].exclusion == INITK_INCLUDED;
}

/* Is j in i's needs (or, with after, in its after)? Only valid once
 * resolved. */
static bool needs_it(const struct initk_service *s, size_t j)
{
    for (uint32_t k = 0; k < s->need_count; k++)
        if (s->need_index[k] == j)
            return true;
    return false;
}

static bool after_it(const struct initk_service *s, size_t j)
{
    for (uint32_t k = 0; k < s->after_count; k++)
        if (s->after_index[k] == j)
            return true;
    return false;
}

/* --------------------------------------------------- text, appended -- */

/* A message built a piece at a time; a piece that doesn't fit ends it
 * with "...", so a cut message never looks whole. */
struct text {
    char  *buffer;
    size_t size, used;
    bool   cut;
};

static void add(struct text *t, const char *format, ...) PRINTF_FORMAT(2, 3);
static void add(struct text *t, const char *format, ...)
{
    if (t->cut)
        return;
    va_list args;
    va_start(args, format);
    size_t room = t->size - t->used;
    size_t n = vsnprintf(t->buffer + t->used, room, format, args);
    va_end(args);
    if (n < room) {
        t->used += n;
        return;
    }
    t->cut = true;
    if (t->size >= 4)
        memcpy(t->buffer + t->size - 4, "...", 4);
}

/* ------------------------------------------------------ 1. resolving -- */

static void resolve(struct initk_registry *r)
{
    for (size_t i = 0; i < r->count; i++) {
        struct initk_service *s = &r->services[i];
        if (s->exclusion == INITK_REFUSED)
            continue;
        for (uint32_t k = 0; k < s->need_count; k++) {
            int j = initk_find(r, s->needs[k]);
            if (j < 0)
                initk_refuse(r, i, s->needs_line,
                             "needs '%s', but there is no such service (no %s.conf)",
                             s->needs[k], s->needs[k]);
            else
                s->need_index[k] = (uint8_t)j;
        }
        for (uint32_t k = 0; k < s->after_count; k++) {
            int j = initk_find(r, s->after[k]);
            if (j < 0)
                initk_refuse(r, i, s->after_line,
                             "after names '%s', but there is no such service (no %s.conf)",
                             s->after[k], s->after[k]);
            else
                s->after_index[k] = (uint8_t)j;
        }
    }
}

/* ---------------------------------------------------- 2. the session -- */

static void one_of_role(struct initk_registry *r, enum initk_role role, const char *what)
{
    size_t count = 0;
    for (size_t i = 0; i < r->count; i++)
        if (r->services[i].exclusion != INITK_REFUSED && r->services[i].role == role)
            count++;
    if (count < 2)
        return;
    for (size_t i = 0; i < r->count; i++)
        if (r->services[i].exclusion != INITK_REFUSED && r->services[i].role == role)
            initk_refuse(r, i, 0, "%zu services have role = \"%s\"; only one may be the "
                         "%s", count, initk_role_name(role), what);
}

static void one_session(struct initk_registry *r)
{
    one_of_role(r, INITK_ROLE_SESSION, "session service");
    one_of_role(r, INITK_ROLE_NET, "network service");
    one_of_role(r, INITK_ROLE_ACCOUNTS, "account service");
    one_of_role(r, INITK_ROLE_DISKS, "disk service");
}

/* An account a service runs as that is not listed yet is fine while an
 * account service will publish it (a service account such as netk); with
 * none, it never will: said now, and the start fails if it is still
 * missing then. */
static void unknown_users(struct initk_registry *r)
{
    for (size_t i = 0; i < r->count; i++)
        if (r->services[i].exclusion != INITK_REFUSED &&
            r->services[i].role == INITK_ROLE_ACCOUNTS)
            return;
    for (size_t i = 0; i < r->count; i++) {
        const struct initk_service *s = &r->services[i];
        if (s->exclusion != INITK_REFUSED && s->user_unknown_line != 0)
            initk_problem(r, INITK_WARNING, s->file, s->user_unknown_line,
                          "there is no account '%s', and no account service to make it: "
                          "'%s' can't start until there is", s->user, s->name);
    }
}

/* ------------------------------------------------- 3. boot options -- */

static void boot_options(struct initk_registry *r, const char *options)
{
    static const char prefix[] = "service.";
    const size_t prefix_length = sizeof prefix - 1;
    const char *p = options != NULL ? options : "";
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
            p++;
        const char *start = p;
        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r')
            p++;
        size_t length = (size_t)(p - start);
        if (length <= prefix_length || strncmp(start, prefix, prefix_length) != 0)
            continue;                       /* not ours: another option */
        int shown = length > 80 ? 80 : (int)length;
        const char *name = start + prefix_length;
        const char *eq = memchr(name, '=', (size_t)(p - name));
        if (eq == NULL || (size_t)(p - eq - 1) != 3 || strncmp(eq + 1, "off", 3) != 0) {
            initk_problem(r, INITK_WARNING, "", 0,
                          "boot option '%.*s' not understood (only service.<name>=off is): "
                          "ignored", shown, start);
            continue;
        }
        char wanted[INITK_NAME_SIZE];
        size_t name_length = (size_t)(eq - name);
        int i = -1;
        if (name_length > 0 && name_length <= INITK_NAME_MAX) {
            memcpy(wanted, name, name_length);
            wanted[name_length] = '\0';
            i = initk_find(r, wanted);
        }
        if (i < 0) {
            initk_problem(r, INITK_WARNING, "", 0,
                          "boot option '%.*s': there is no such service; ignored", shown,
                          start);
            continue;
        }
        struct initk_service *s = &r->services[i];
        s->exclusion = INITK_DISABLED;
        snprintf(s->excluded_why, sizeof s->excluded_why,
                 "off for this boot (service.%s=off)", s->name);
    }
}

/* ---------------------------------------- 3b. root's list (K148) -- */

/*
 * The services the system can't do without, which root's list may never
 * turn off: a critical one (or one whose `critical` line is broken: a
 * guess would be a gamble), a protected one (securityk, accountk), the
 * account and the session service (without them nobody logs in, and the
 * rescue console would follow), and - over and over - every service one
 * of those needs. Worked out by name, so a file refused for another
 * reason still counts.
 */
static void find_required(struct initk_registry *r)
{
    for (size_t i = 0; i < r->count; i++) {
        struct initk_service *s = &r->services[i];
        s->required = true;
        if (!s->critical_known)
            strlcpy(s->required_why, "its file is broken where it says whether it is critical",
                    sizeof s->required_why);
        else if (s->critical)
            strlcpy(s->required_why, "it is critical: the system can't work without it",
                    sizeof s->required_why);
        else if (s->protect_requested)
            strlcpy(s->required_why, "it is protected", sizeof s->required_why);
        else if (s->role == INITK_ROLE_ACCOUNTS || s->role == INITK_ROLE_SESSION)
            snprintf(s->required_why, sizeof s->required_why, "it is the %s service: nobody "
                     "could log in without it",
                     s->role == INITK_ROLE_ACCOUNTS ? "account" : "session");
        else
            s->required = false;
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < r->count; i++) {
            const struct initk_service *s = &r->services[i];
            if (!s->required)
                continue;
            for (uint32_t k = 0; k < s->need_count; k++) {
                int j = initk_find(r, s->needs[k]);
                if (j < 0 || r->services[j].required)
                    continue;
                r->services[j].required = true;
                snprintf(r->services[j].required_why, sizeof r->services[j].required_why,
                         "%s needs it, and the system can't do without %s", s->name, s->name);
                changed = true;
            }
        }
    }
}

/* A line the parser could not read: a warning, and the line is skipped. */
static void override_problem(void *context, unsigned line, const char *message)
{
    struct initk_registry *r = context;
    initk_problem(r, INITK_WARNING, r->overrides_file, line, "%s: skipped", message);
}

static void overrides(struct initk_registry *r)
{
    for (size_t i = 0; i < r->count; i++)
        r->services[i].boot_off = false;
    if (r->overrides == NULL)
        return;
    const char *file = r->overrides_file;
    struct doc d;
    int err = settings_doc_parse(&d, r->overrides, r->overrides_size, override_problem, r);
    if (err < 0) {
        initk_problem(r, INITK_WARNING, file, 0, "%s: ignored, every service starts",
                      err == -ENOMEM ? "out of memory while reading it"
                                     : "not a text file (it has a 0 byte)");
        return;
    }
    for (size_t k = 0; k < d.count; k++) {
        const struct line *l = &d.lines[k];
        if (l->kind == LINE_OTHER)
            continue;                   /* blank, a comment, or reported */
        if (l->kind == LINE_SECTION) {
            if (strcmp(l->section, INITK_OVERRIDES_SECTION) != 0)
                initk_problem(r, INITK_WARNING, file, l->number, "[%.40s] is not a section of "
                              "this file (only [" INITK_OVERRIDES_SECTION "] is): its lines "
                              "are skipped", l->section);
            continue;
        }
        if (strcmp(l->section, INITK_OVERRIDES_SECTION) != 0) {
            if (l->section[0] == '\0')
                initk_problem(r, INITK_WARNING, file, l->number, "%.40s is above ["
                              INITK_OVERRIDES_SECTION "]: skipped", l->key);
            continue;                   /* another section: said at its header */
        }
        int i = initk_find(r, l->key);
        if (i < 0) {
            initk_problem(r, INITK_WARNING, file, l->number, "there is no service '%.40s': "
                          "skipped", l->key);
            continue;
        }
        struct initk_service *s = &r->services[i];
        if (l->value.type != SETTINGS_BOOL) {
            initk_problem(r, INITK_WARNING, file, l->number, "%s: true (it starts at boot) or "
                          "false (it does not) was expected: skipped", s->name);
            continue;
        }
        bool on = l->value.number != 0;
        if (!on && s->required) {
            initk_problem(r, INITK_WARNING, file, l->number, "%s can't be turned off at boot "
                          "(%s): it starts all the same", s->name, s->required_why);
            continue;
        }
        s->boot_off = !on;              /* the last line about it counts */
    }
    settings_doc_free(&d);
    for (size_t i = 0; i < r->count; i++) {
        struct initk_service *s = &r->services[i];
        if (!s->boot_off || s->exclusion == INITK_DISABLED)
            continue;                   /* a boot option said so already */
        s->exclusion = INITK_DISABLED;
        snprintf(s->excluded_why, sizeof s->excluded_why, "turned off at boot by root "
                 "('service enable %s' turns it on again)", s->name);
    }
}

uint8_t initk_boot_list_kind(bool known, const char *device, bool homes_in_memory)
{
    if (known && device != NULL && device[0] != '\0')
        return strncmp(device, "crypt", 5) == 0 ? INIT_BOOT_LIST_ENCRYPTED
                                                 : INIT_BOOT_LIST_DISK;
    /* In memory: for good (no disk, no encrypted homes), or until the
     * encrypted homes (or a disk) take /home's place. */
    return homes_in_memory ? INIT_BOOT_LIST_MEMORY : INIT_BOOT_LIST_LOCKED;
}

/* ---------------------------------------------------------- 4. cycles -- */

/*
 * Tarjan's algorithm: one depth-first walk finds every group of services
 * that can all reach each other (a "strongly connected component"). A
 * group of two or more, or one service that waits for itself, is a
 * cycle. The recursion is at most N deep.
 */
struct tarjan {
    const struct initk_registry *r;
    int  order[N], low[N];          /* order 0: not visited yet             */
    bool on_stack[N];
    int  stack[N], depth;
    int  next;
    int  group[N];                  /* the component each one is in         */
    int  groups;
};

static void visit_edge(struct tarjan *t, int v, int w);

static void strong_connect(struct tarjan *t, int v)
{
    const struct initk_service *s = &t->r->services[v];
    t->order[v] = t->low[v] = ++t->next;
    t->stack[t->depth++] = v;
    t->on_stack[v] = true;
    for (uint32_t k = 0; k < s->need_count; k++)
        visit_edge(t, v, s->need_index[k]);
    for (uint32_t k = 0; k < s->after_count; k++)
        visit_edge(t, v, s->after_index[k]);
    if (t->low[v] == t->order[v]) {
        int w;
        do {
            w = t->stack[--t->depth];
            t->on_stack[w] = false;
            t->group[w] = t->groups;
        } while (w != v);
        t->groups++;
    }
}

static void visit_edge(struct tarjan *t, int v, int w)
{
    if (!included(t->r, (size_t)w))
        return;
    if (t->order[w] == 0) {
        strong_connect(t, w);
        if (t->low[w] < t->low[v])
            t->low[v] = t->low[w];
    } else if (t->on_stack[w] && t->order[w] < t->low[v]) {
        t->low[v] = t->order[w];
    }
}

/* How v waits for w, for the message. */
static const char *edge_word(const struct initk_service *v, size_t w)
{
    return needs_it(v, w) ? "needs" : "after";
}

/* One cycle through `first` inside its group, found breadth first:
 * path[0] = first, ..., path[n-1], and path[n-1] waits for first.
 * Returns n. */
static int cycle_path(const struct initk_registry *r, const int *group, int first,
                      int path[N])
{
    int from[N], queue[N], head = 0, tail = 0;
    for (int i = 0; i < N; i++)
        from[i] = -2;                       /* -2: not reached */
    from[first] = -1;
    queue[tail++] = first;
    while (head < tail) {
        int v = queue[head++];
        const struct initk_service *s = &r->services[v];
        for (uint32_t k = 0; k < s->need_count + s->after_count; k++) {
            int w = k < s->need_count ? s->need_index[k] : s->after_index[k - s->need_count];
            if (!included(r, (size_t)w) || group[w] != group[first])
                continue;
            if (w == first) {
                int n = 0;
                for (int x = v; x != -1; x = from[x])
                    n++;
                int at = n;
                for (int x = v; x != -1; x = from[x])
                    path[--at] = x;
                return n;
            }
            if (from[w] == -2) {
                from[w] = v;
                queue[tail++] = w;
            }
        }
    }
    path[0] = first;                        /* not reached: a group is a cycle */
    return 1;
}

static void find_cycles(struct initk_registry *r)
{
    static struct tarjan t;
    memset(&t, 0, sizeof t);
    t.r = r;
    for (size_t v = 0; v < r->count; v++)
        if (included(r, v) && t.order[v] == 0)
            strong_connect(&t, (int)v);

    for (int g = 0; g < t.groups; g++) {
        int members[N], count = 0;
        for (size_t v = 0; v < r->count; v++)
            if (included(r, v) && t.group[v] == g)
                members[count++] = (int)v;
        if (count == 0)
            continue;
        const struct initk_service *head = &r->services[members[0]];
        bool self = needs_it(head, (size_t)members[0]) || after_it(head, (size_t)members[0]);
        if (count == 1 && !self)
            continue;

        int path[N];
        int n = cycle_path(r, t.group, members[0], path);
        char edges[INITK_MESSAGE_SIZE];
        struct text e = { edges, sizeof edges, 0, false };
        edges[0] = '\0';
        for (int k = 0; k < n; k++) {
            const struct initk_service *v = &r->services[path[k]];
            int w = path[(k + 1) % n];
            if (w == path[k])
                add(&e, "%s%s %s itself", k ? ", " : "", v->name, edge_word(v, (size_t)w));
            else
                add(&e, "%s%s %s %s", k ? ", " : "", v->name, edge_word(v, (size_t)w),
                    r->services[w].name);
        }
        char names[INITK_MESSAGE_SIZE];
        struct text m = { names, sizeof names, 0, false };
        names[0] = '\0';
        for (int k = 0; k < count; k++)
            add(&m, "%s%s", k == 0 ? "" : k == count - 1 ? " and " : ", ",
                r->services[members[k]].name);

        /* Reported once, at the first member's line for the edge that
         * starts the cycle. */
        int second = path[n > 1 ? 1 : 0];
        unsigned line = needs_it(head, (size_t)second) ? head->needs_line : head->after_line;
        if (count == 1)
            initk_problem(r, INITK_ERROR, head->file, line,
                          "%s waits for itself (%s): it can't start", head->name, edges);
        else
            initk_problem(r, INITK_ERROR, head->file, line,
                          "dependency cycle between %s (%s): none of them starts", names, edges);
        for (int k = 0; k < count; k++) {
            struct initk_service *s = &r->services[members[k]];
            s->exclusion = INITK_IN_CYCLE;
            snprintf(s->excluded_why, sizeof s->excluded_why, "in a dependency cycle (%s)",
                     edges);
        }
    }
}

/* ------------------------------------------------------ 5. spreading -- */

static bool broken(enum initk_exclusion e)
{
    return e == INITK_REFUSED || e == INITK_IN_CYCLE || e == INITK_NEEDS_BROKEN;
}

static bool off(enum initk_exclusion e)
{
    return e == INITK_DISABLED || e == INITK_NEEDS_DISABLED;
}

static void spread(struct initk_registry *r)
{
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < r->count; i++) {
            struct initk_service *s = &r->services[i];
            /* Only upwards: in -> off -> broken. A service first left out
             * because one need is off is marked broken when another need
             * turns out broken: the mistake is the more useful thing to
             * say, and it decides failed versus stopped. */
            if (s->exclusion != INITK_INCLUDED && s->exclusion != INITK_NEEDS_DISABLED)
                continue;
            for (uint32_t k = 0; k < s->need_count; k++) {
                const struct initk_service *n = &r->services[s->need_index[k]];
                if (broken(n->exclusion)) {
                    s->exclusion = INITK_NEEDS_BROKEN;
                    snprintf(s->excluded_why, sizeof s->excluded_why,
                             "needs '%s', which can't start (%s)", n->name,
                             n->exclusion == INITK_REFUSED ? "its file has problems" :
                             n->exclusion == INITK_IN_CYCLE ? "it is in a dependency cycle" :
                             "it needs a service that can't start");
                    changed = true;
                    break;
                }
            }
            if (s->exclusion != INITK_INCLUDED)
                continue;
            for (uint32_t k = 0; k < s->need_count; k++) {
                const struct initk_service *n = &r->services[s->need_index[k]];
                if (off(n->exclusion)) {
                    s->exclusion = INITK_NEEDS_DISABLED;
                    snprintf(s->excluded_why, sizeof s->excluded_why,
                             "needs '%s', which is %s", n->name,
                             n->exclusion == INITK_DISABLED ? "off for this boot" :
                             "left out for this boot");
                    changed = true;
                    break;
                }
            }
        }
    }
}

/* ------------------------------------------------------------ prepare -- */

void initk_reread_overrides(struct initk_registry *r)
{
    overrides(r);
    spread(r);
}

void initk_prepare(struct initk_registry *r, const char *options)
{
    resolve(r);
    one_session(r);
    unknown_users(r);
    boot_options(r, options);
    find_required(r);
    overrides(r);
    find_cycles(r);
    spread(r);

    for (size_t i = 0; i < r->count; i++) {
        struct initk_service *s = &r->services[i];
        memset(&s->run, 0, sizeof s->run);
        s->run.backoff_ms = INITK_BACKOFF_FIRST_MS;
        if (s->exclusion == INITK_INCLUDED) {
            s->run.state = INITK_STOPPED;
            s->run.wanted = true;
        } else {
            s->run.state = off(s->exclusion) ? INITK_STOPPED : INITK_FAILED;
            s->run.wanted = false;
            strlcpy(s->run.why, s->excluded_why, sizeof s->run.why);
        }
    }
    r->prepared = true;
}

/* ----------------------------------------------------------- deciding -- */

/* The run states, as the decisions see them: the real ones, or a
 * simulation's. */
struct view {
    enum initk_state state[N];
    bool wanted[N];
    bool shutting_down;
};

static void real_view(const struct initk_registry *r, struct view *v)
{
    memset(v, 0, sizeof *v);
    for (size_t i = 0; i < r->count; i++) {
        v->state[i] = r->services[i].run.state;
        v->wanted[i] = r->services[i].run.wanted;
    }
    v->shutting_down = r->shutting_down;
}

/*
 * Is j starting, or going to start without anything else being asked
 * for: stopped and wanted, with every need ready or itself going to
 * start? (`after` waits for those.) A service waiting to restart is not
 * counted: an optional service in a crash loop must not hold up others
 * that only asked to come after it. Needs among included services have
 * no cycles, so the recursion ends; `memo` keeps it linear
 * (0 unknown, 1 yes, 2 no).
 */
static bool pending(const struct initk_registry *r, const struct view *v, size_t j,
                    uint8_t *memo)
{
    if (memo[j] != 0)
        return memo[j] == 1;
    bool yes = v->state[j] == INITK_STARTING;
    if (!yes && included(r, j) && !v->shutting_down && v->state[j] == INITK_STOPPED &&
        v->wanted[j]) {
        yes = true;
        const struct initk_service *s = &r->services[j];
        for (uint32_t k = 0; k < s->need_count && yes; k++) {
            size_t n = s->need_index[k];
            yes = v->state[n] == INITK_READY || pending(r, v, n, memo);
        }
    }
    memo[j] = yes ? 1 : 2;
    return yes;
}

static bool may_start_in(const struct initk_registry *r, const struct view *v, size_t i,
                         uint64_t now_ms)
{
    if (i >= r->count || !included(r, i) || v->shutting_down)
        return false;
    const struct initk_service *s = &r->services[i];
    bool due = (v->state[i] == INITK_STOPPED && v->wanted[i]) ||
               (v->state[i] == INITK_WAITING && now_ms >= s->run.deadline_ms);
    if (!due)
        return false;
    for (uint32_t k = 0; k < s->need_count; k++)
        if (v->state[s->need_index[k]] != INITK_READY)
            return false;
    uint8_t memo[N] = { 0 };
    for (uint32_t k = 0; k < s->after_count; k++) {
        size_t j = s->after_index[k];
        if (included(r, j) && pending(r, v, j, memo))
            return false;
    }
    return true;
}

static bool may_stop_in(const struct initk_registry *r, const struct view *v, size_t i)
{
    if (i >= r->count)
        return false;
    enum initk_state st = v->state[i];
    if (st != INITK_STARTING && st != INITK_READY && st != INITK_WAITING)
        return false;
    /* Whoever needs it stops first. At shutdown, when everything stops,
     * `after` is reversed too: whoever starts after it stops before it
     * (sessionk before securityk). A single stop request leaves the
     * services that are only `after` it running, so it does not wait for
     * them then. The graph has no cycle over either kind of edge. */
    for (size_t k = 0; k < r->count; k++) {
        if (k == i || !included(r, k))
            continue;
        const struct initk_service *o = &r->services[k];
        if (!needs_it(o, i) && !(v->shutting_down && after_it(o, i)))
            continue;
        if (v->state[k] != INITK_STOPPED && v->state[k] != INITK_FAILED)
            return false;
    }
    return true;
}

bool initk_may_start(const struct initk_registry *r, size_t i, uint64_t now_ms)
{
    struct view v;
    real_view(r, &v);
    return may_start_in(r, &v, i, now_ms);
}

int initk_failed_need(const struct initk_registry *r, size_t i)
{
    if (i >= r->count || !included(r, i))
        return -1;
    const struct initk_service *s = &r->services[i];
    bool waiting = (s->run.state == INITK_STOPPED && s->run.wanted) ||
                   s->run.state == INITK_WAITING;
    if (!waiting)
        return -1;
    for (uint32_t k = 0; k < s->need_count; k++)
        if (r->services[s->need_index[k]].run.state == INITK_FAILED)
            return s->need_index[k];
    return -1;
}

bool initk_may_stop(const struct initk_registry *r, size_t i)
{
    struct view v;
    real_view(r, &v);
    return may_stop_in(r, &v, i);
}

bool initk_may_stop_leaving(const struct initk_registry *r, size_t i)
{
    if (i >= r->count)
        return false;
    enum initk_state st = r->services[i].run.state;
    if (st != INITK_STARTING && st != INITK_READY && st != INITK_WAITING)
        return false;
    /* Unlike may_stop_in, every service counts, included or not: a
     * re-read list leaves out a service and what needs it together, and
     * both still run (audit 16 L7). */
    for (size_t k = 0; k < r->count; k++) {
        if (k == i || !needs_it(&r->services[k], i))
            continue;
        enum initk_state o = r->services[k].run.state;
        if (o != INITK_STOPPED && o != INITK_FAILED)
            return false;
    }
    return true;
}

void initk_begin_shutdown(struct initk_registry *r)
{
    r->shutting_down = true;
    for (size_t i = 0; i < r->count; i++)
        r->services[i].run.wanted = false;
}

bool initk_all_stopped(const struct initk_registry *r)
{
    for (size_t i = 0; i < r->count; i++)
        if (r->services[i].run.state != INITK_STOPPED &&
            r->services[i].run.state != INITK_FAILED)
            return false;
    return true;
}

/* ------------------------------------------------------------ waves -- */

unsigned initk_start_waves(const struct initk_registry *r, unsigned wave[INITK_SERVICES_MAX])
{
    struct view v;
    memset(&v, 0, sizeof v);
    for (size_t i = 0; i < N; i++)
        wave[i] = 0;
    for (size_t i = 0; i < r->count; i++) {
        v.state[i] = included(r, i) ? INITK_STOPPED
                     : off(r->services[i].exclusion) ? INITK_STOPPED : INITK_FAILED;
        v.wanted[i] = included(r, i);
    }
    unsigned waves = 0;
    for (;;) {
        bool start[N] = { false };
        bool any = false;
        for (size_t i = 0; i < r->count; i++) {
            start[i] = may_start_in(r, &v, i, 0);
            any = any || start[i];
        }
        if (!any)
            break;
        waves++;
        /* A wave starts together, then is ready together. */
        for (size_t i = 0; i < r->count; i++)
            if (start[i]) {
                v.state[i] = INITK_READY;
                wave[i] = waves;
            }
    }
    return waves;
}

unsigned initk_stop_waves(const struct initk_registry *r, unsigned wave[INITK_SERVICES_MAX])
{
    struct view v;
    memset(&v, 0, sizeof v);
    for (size_t i = 0; i < N; i++)
        wave[i] = 0;
    for (size_t i = 0; i < r->count; i++)
        v.state[i] = included(r, i) ? INITK_READY : INITK_STOPPED;
    v.shutting_down = true;
    unsigned waves = 0;
    for (;;) {
        bool stop[N] = { false };
        bool any = false;
        for (size_t i = 0; i < r->count; i++) {
            stop[i] = may_stop_in(r, &v, i);
            any = any || stop[i];
        }
        if (!any)
            break;
        waves++;
        for (size_t i = 0; i < r->count; i++)
            if (stop[i]) {
                v.state[i] = INITK_STOPPED;
                wave[i] = waves;
            }
    }
    return waves;
}

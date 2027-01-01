/*
 * page_agents.c - AI and agents: the agents acting for you, what each may
 * do and what it did, and the controls to pause, resume and stop them
 * (K481; docs/AGENTS.md, docs/AI.md section 3.1).
 *
 * WHAT IT SHOWS. Every agent the kernel lets this person see (AGENT_LIST:
 * their own, or all for root): its state, its programs, its grants and
 * refusals. Choosing one opens it: its grants, each with Revoke, and its
 * newest action records (AGENT_GRANTS, AGENT_RECORDS) - what it did and
 * what it was refused, with the rule that decided.
 *
 * WHAT IT DOES. Pause / Resume / Stop / Revoke call the same kernel
 * operations as `agents pause` and the rest; the kernel checks who may
 * (an agent's owner or root) and answers, and the page says the answer
 * in words. Nothing here makes an agent or gives a grant: that is the
 * `agents` command's (and later an app's), so this page can only ever
 * take power away, never add it. Ctrl+Alt+Pause pauses every agent from
 * the keyboard, whatever has the screen (src/input); Pause All here does
 * the same for the agents this person may pause, one call each.
 *
 * REQUESTS. "Agents may ask you" is the system setting [agents] requests
 * (system_prefs.h): when off, the desktop's portal answers an agent's
 * AGENT_ASK at once with a refusal that names this setting
 * (AGENT_ANSWER_DENY_SETTING; desktop/portal.c).
 *
 * The page reads the list again every second while shown (tick), so an
 * agent that starts, is paused from a terminal or gets refused shows up
 * without a click.
 */
#include "settingsapp.h"
#include "security.h"
#include "system_prefs.h"

enum { ID_OPEN = 1, ID_PAUSE, ID_STOP, ID_REVOKE, ID_ALL, ID_ASK };

#define RECORDS_SHOWN 8

static struct agent_info agents[AGENTS_MAX];
static int agent_count;
static int list_error;              /* the last AGENT_LIST error, or 0     */
static uint32_t open_id;            /* the agent opened (its id), 0 none   */
static struct agent_grant grants[AGENT_GRANTS_MAX];
static int grant_count;
static struct agent_record records[AGENT_RECORDS_KEPT];
static int record_count;

static const struct agent_info *find(uint32_t id)
{
    for (int i = 0; i < agent_count; i++)
        if (agents[i].id == id)
            return &agents[i];
    return NULL;
}

/* Read everything again. True if anything shown changed. */
static bool read_all(void)
{
    struct agent_info was[AGENTS_MAX];
    int was_count = agent_count, was_grants = grant_count, was_records = record_count;
    uint64_t was_last = record_count > 0 ? records[record_count - 1].seq : 0;
    memcpy(was, agents, sizeof was);
    long n = agent_list(agents, AGENTS_MAX);
    list_error = n < 0 ? (int)n : 0;
    agent_count = n < 0 ? 0 : n > AGENTS_MAX ? AGENTS_MAX : (int)n;
    if (open_id != 0 && find(open_id) == NULL)
        open_id = 0;                    /* removed meanwhile */
    grant_count = record_count = 0;
    if (open_id != 0) {
        long g = agent_grants(open_id, grants, AGENT_GRANTS_MAX);
        grant_count = g < 0 ? 0 : g > AGENT_GRANTS_MAX ? AGENT_GRANTS_MAX : (int)g;
        long r = agent_records(open_id, records, AGENT_RECORDS_KEPT, 0);
        record_count = r < 0 ? 0 : r > AGENT_RECORDS_KEPT ? AGENT_RECORDS_KEPT : (int)r;
    }
    uint64_t last = record_count > 0 ? records[record_count - 1].seq : 0;
    return agent_count != was_count || memcmp(was, agents, sizeof was) != 0 ||
           grant_count != was_grants || record_count != was_records || last != was_last;
}

static void enter(void)
{
    read_all();
}

static bool tick(void)
{
    return read_all();
}

/* "3 programs, 2 grants, 1 refusal" */
static void summary(const struct agent_info *a, char *out, size_t size)
{
    snprintf(out, size, "%s. %u program%s, %u grant%s, %lu refusal%s",
             a->state == AGENT_STATE_ACTIVE ? "Active"
             : a->state == AGENT_STATE_PAUSED ? "Paused" : "Stopped",
             a->processes, a->processes == 1 ? "" : "s", a->grants, a->grants == 1 ? "" : "s",
             (unsigned long)a->refusals, a->refusals == 1 ? "" : "s");
}

static enum part_dot state_dot(uint32_t state)
{
    return state == AGENT_STATE_ACTIVE ? DOT_GOOD
         : state == AGENT_STATE_PAUSED ? DOT_WARNING : DOT_GREY;
}

static int count_in(uint32_t state)
{
    int n = 0;
    for (int i = 0; i < agent_count; i++)
        n += agents[i].state == state;
    return n;
}

/* An agent's row: the state dot, its name and summary; Details, Pause or
 * Resume, and Stop. */
static void agent_row(kui_ui *ui, int index)
{
    const struct agent_info *a = &agents[index];
    char line[128];
    summary(a, line, sizeof line);
    part_row_open(ui, a->name, line);
    part_dot(ui, state_dot(a->state));
    kui_button(ui, a->id == open_id ? "Hide" : "Details", .key = kui_key("open"),
               .msg = PMC(ID_OPEN, index), .variant = KUI_BUTTON_FLAT);
    kui_button(ui, a->state == AGENT_STATE_PAUSED ? "Resume" : "Pause", .key = kui_key("ctl"),
               .msg = PMC(ID_PAUSE, index),
               .flags = a->state != AGENT_STATE_STOPPED || a->processes > 0 ? 0 : KUI_DISABLED);
    kui_button(ui, "Stop", .key = kui_key("stop"), .msg = PMC(ID_STOP, index),
               .variant = KUI_BUTTON_DANGER, .flags = a->processes > 0 ? 0 : KUI_DISABLED);
    part_close(ui);
}

/* The opened agent: its grants (each with Revoke) and newest records. */
static void view_opened(kui_ui *ui, const struct agent_info *a)
{
    char heading[AGENT_NAME_MAX + 32];
    snprintf(heading, sizeof heading, "What %s may do", a->name);
    part_heading(ui, heading);
    if (grant_count == 0) {
        part_note(ui, "Nothing: it has no grants, so every file outside its own and every "
                      "connection is refused.");
    } else {
        part_card_open(ui, "grants");
        for (int i = 0; i < grant_count; i++) {
            if (i > 0)
                part_line(ui);
            char text[AGENT_GRANT_TEXT_MAX], detail[64];
            agent_grant_format(&grants[i], text, sizeof text);
            snprintf(detail, sizeof detail, "Used %lu time%s%s", (unsigned long)grants[i].uses,
                     grants[i].uses == 1 ? "" : "s",
                     grants[i].expires_ms != 0 ? ". Ends on its own" : "");
            part_action(ui, text, detail, "Revoke", ID_REVOKE, i, PART_NORMAL, true);
        }
        part_close(ui);
    }
    snprintf(heading, sizeof heading, "What %s did", a->name);
    part_heading(ui, heading);
    if (record_count == 0) {
        part_note(ui, "No records in memory. `agents records` and its log file have the older "
                      "ones.");
        return;
    }
    int shown = record_count < RECORDS_SHOWN ? record_count : RECORDS_SHOWN;
    part_card_open(ui, "records");
    for (int i = 0; i < shown; i++) {
        const struct agent_record *r = &records[record_count - 1 - i];   /* newest first */
        if (i > 0)
            part_line(ui);
        char label[200], detail[160], when[TIME_STRING_SIZE] = "no clock";
        snprintf(label, sizeof label, "%s%s%s%s", r->result < 0 ? "Refused: " : "",
                 agent_record_kind_name(r->kind), r->target[0] ? "  " : "", r->target);
        if (r->time != 0) {
            struct date_time dt;
            time_from_unix(r->time, &dt);
            time_format(&dt, when);
        }
        snprintf(detail, sizeof detail, "%s%s%s", when, r->detail[0] ? ". " : "", r->detail);
        /* The record's sequence number keys the row: two alike records
         * stay two rows, and a new one doesn't shift the others' ids. */
        char key[32];
        snprintf(key, sizeof key, "#%lu", (unsigned long)r->seq);
        part_value(ui, label, detail, key);
    }
    part_close(ui);
    part_note(ui, "Newest first. `agents records NAME` has all of them; each agent's log is a "
                  "chain `security verify` checks.");
}

static void view(kui_ui *ui)
{
    int active = count_in(AGENT_STATE_ACTIVE), paused = count_in(AGENT_STATE_PAUSED);
    char line[96];
    if (list_error < 0)
        snprintf(line, sizeof line, "The agents can't be read: %s", error_name(list_error));
    else if (agent_count == 0)
        strlcpy(line, "No agents act for you", sizeof line);
    else
        snprintf(line, sizeof line, "%d active, %d paused, %d stopped", active, paused,
                 agent_count - active - paused);
    part_hero(ui, ICON_AGENTS, "AI and agents", line,
              list_error < 0 ? DOT_WARNING : paused > 0 ? DOT_WARNING
              : active > 0 ? DOT_GOOD : DOT_GREY);

    part_heading(ui, "Agents");
    if (list_error >= 0 && agent_count == 0) {
        part_note(ui, "An agent is a program with its own identity and no rights until you "
                      "grant them: `agents make NAME` makes one, `agents grant` gives it a "
                      "folder or a network address.");
    } else if (agent_count > 0) {
        part_card_open(ui, "agents");
        for (int i = 0; i < agent_count; i++) {
            if (i > 0)
                part_line(ui);
            agent_row(ui, i);
        }
        part_line(ui);
        part_action(ui, "All agents",
                    "Ctrl+Alt+Pause pauses every agent too, whatever is on the screen",
                    paused > 0 && active == 0 ? "Resume All" : "Pause All", ID_ALL, 0,
                    PART_NORMAL, active > 0 || paused > 0);
        part_close(ui);
    }
    part_note(ui, "Pause holds an agent's programs; Stop ends them (the agent and its grants "
                  "stay); Revoke takes a grant back at once. Nothing here gives an agent "
                  "more: only you, with `agents grant`.");

    part_heading(ui, "Requests");
    struct system_prefs prefs;
    app_system_prefs(&prefs);
    part_card_open(ui, "requests");
    part_switch(ui, "Agents may ask you",
                "An agent refused something may ask you for it in a dialog. Off: it is "
                "refused at once, and told this setting decided",
                ID_ASK, prefs.agent_requests == SYSTEM_AGENTS_ASK, app.system != NULL);
    part_close(ui);

    const struct agent_info *a = find(open_id);
    if (a != NULL)
        view_opened(ui, a);
}

static void done(const char *what, const char *name, long result)
{
    if (result < 0)
        app_toast(true, "%s %s: %s.", what, name,
                  result == -EPERM || result == -EACCES
                      ? "only its owner or root may" : error_name((int)result));
    read_all();
}

/* Pause (or resume) every agent this person may: each its own call, the
 * kernel checks each. Counts what it could not. */
static void all(bool resume)
{
    int failed = 0, changed = 0;
    long first = 0;
    for (int i = 0; i < agent_count; i++) {
        const struct agent_info *a = &agents[i];
        if (resume ? a->state != AGENT_STATE_PAUSED : a->state != AGENT_STATE_ACTIVE)
            continue;
        long r = resume ? agent_resume(a->id) : agent_pause(a->id);
        if (r < 0) {
            if (failed++ == 0)
                first = r;
        } else {
            changed++;
        }
    }
    if (failed > 0)
        app_toast(true, "%d agent%s could not be %s: %s.", failed, failed == 1 ? "" : "s",
                  resume ? "resumed" : "paused",
                  first == -EPERM || first == -EACCES ? "only its owner or root may"
                                                      : error_name((int)first));
    else if (changed > 0)
        app_toast(false, "%s %d agent%s.", resume ? "Resumed" : "Paused", changed,
                  changed == 1 ? "" : "s");
    read_all();
}

static void update(int id, int value, const struct kui_msg *m)
{
    if (id == ID_ASK) {
        struct system_prefs prefs;
        app_system_prefs(&prefs);
        prefs.agent_requests = m->value != 0 ? SYSTEM_AGENTS_ASK : SYSTEM_AGENTS_NEVER;
        if (app_save_system(&prefs))
            app_toast(false, m->value != 0 ? "Agents may ask you for what they were refused."
                                           : "Agents' requests are refused at once now.");
        return;
    }
    if (id == ID_ALL) {
        all(count_in(AGENT_STATE_PAUSED) > 0 && count_in(AGENT_STATE_ACTIVE) == 0);
        return;
    }
    if (id == ID_REVOKE) {
        const struct agent_info *a = find(open_id);
        if (a == NULL || value < 0 || value >= grant_count)
            return;
        done("Revoke a grant of", a->name, agent_revoke(a->id, grants[value].id));
        return;
    }
    if (value < 0 || value >= agent_count)
        return;
    const struct agent_info *a = &agents[value];
    switch (id) {
    case ID_OPEN:
        open_id = open_id == a->id ? 0 : a->id;
        read_all();
        break;
    case ID_PAUSE:
        if (a->state == AGENT_STATE_PAUSED)
            done("Resume", a->name, agent_resume(a->id));
        else
            done("Pause", a->name, agent_pause(a->id));
        break;
    case ID_STOP:
        done("Stop", a->name, agent_stop(a->id));
        break;
    default:
        break;
    }
}

const struct page page_agents = {
    .name = "AI and agents",
    .key = "security/agents",
    .aliases = "agents|ai",
    .keywords = "Agents|AI=Agents|Assistant=Agents|Pause=Agents|Stop=Agents|Grants=Agents|"
                "Revoke=Agents|Records=Agents|Permissions=Agents|Pause all=Agents|"
                "Agents may ask you|Requests=Agents may ask you|Ask=Agents may ask you",
    .icon = ICON_AGENTS,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,    .person_only = true,
};

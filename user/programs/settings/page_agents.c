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
 * the keyboard, whatever has the screen (src/input).
 *
 * The page reads the list again every second while shown (tick), so an
 * agent that starts, is paused from a terminal or gets refused shows up
 * without a click.
 */
#include "settingsapp.h"
#include "security.h"

enum { ID_OPEN = 1, ID_PAUSE, ID_STOP, ID_REVOKE };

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

/* "3 programs  -  2 grants  -  1 refusal" */
static void summary(const struct agent_info *a, char *out, size_t size)
{
    snprintf(out, size, "%u program%s  -  %u grant%s  -  %lu refusal%s", a->processes,
             a->processes == 1 ? "" : "s", a->grants, a->grants == 1 ? "" : "s",
             (unsigned long)a->refusals, a->refusals == 1 ? "" : "s");
}

static uint32_t state_color(uint32_t state)
{
    return state == AGENT_STATE_ACTIVE ? COLOR_GOOD
         : state == AGENT_STATE_PAUSED ? COLOR_WARNING : COLOR_TEXT_3;
}

/* An agent's row: the state dot, name, state and summary; Pause or
 * Resume, and Stop. The row itself opens the agent. */
static void agent_row(struct gfx_surface *s, struct gfx_rect row, int index)
{
    const struct agent_info *a = &agents[index];
    bool opened = a->id == open_id;
    if (control_hovered(ID_OPEN, index) || opened)
        gfx_fill_round_rect(s, gfx_rect_inset(row, 4), 7, COLOR_HOVER);
    control_add(row, ID_OPEN, index, CONTROL_CHOICE, true);
    if (control_focused(ID_OPEN, index) && controls.focus_visible)
        draw_focus_ring(s, gfx_rect_inset(row, 4), 7);
    draw_status_dot(s, (float)row.x + 22.0f, (float)row.y + 18.0f, state_color(a->state));
    char title[AGENT_NAME_MAX + 16], line[96];
    snprintf(title, sizeof title, "%s  (%s)", a->name, agent_state_name(a->state));
    summary(a, line, sizeof line);
    int32_t buttons = 200;
    draw_row(s, gfx_rect_make(row.x + 20, row.y, row.w - 20 - buttons, row.h), title, line,
             NULL);
    int32_t right = row.x + row.w - CARD_PAD, cy = row.y + row.h / 2;
    const char *stop = "Stop";
    int32_t sw = button_width(stop);
    ui_button(s, gfx_rect_make(right - sw, cy - 15, sw, 30), ID_STOP, index, stop,
              BUTTON_DANGER, a->processes > 0);
    const char *hold = a->state == AGENT_STATE_PAUSED ? "Resume" : "Pause";
    int32_t hw = button_width("Resume");
    ui_button(s, gfx_rect_make(right - sw - 8 - hw, cy - 15, hw, 30), ID_PAUSE, index, hold,
              BUTTON_NORMAL, a->state != AGENT_STATE_STOPPED || a->processes > 0);
}

/* The opened agent: its grants (each with Revoke) and newest records. */
static int32_t draw_opened(struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                           const struct agent_info *a)
{
    char heading[AGENT_NAME_MAX + 32];
    snprintf(heading, sizeof heading, "What %s may do", a->name);
    y = draw_heading(s, x, y, w, heading);
    if (grant_count == 0) {
        y = draw_note(s, x, y, w, "Nothing: it has no grants, so every file outside its own "
                      "and every connection is refused.") + 12;
    } else {
        struct gfx_rect card = gfx_rect_make(x, y, w, grant_count * ROW_H + 8);
        draw_card(s, card);
        for (int i = 0; i < grant_count; i++) {
            struct gfx_rect row = gfx_rect_make(x, y + 4 + i * ROW_H, w, ROW_H);
            if (i > 0)
                draw_separator(s, x + 16, row.y, w - 32);
            char text[AGENT_GRANT_TEXT_MAX], detail[64];
            agent_grant_format(&grants[i], text, sizeof text);
            snprintf(detail, sizeof detail, "Used %lu time%s%s", (unsigned long)grants[i].uses,
                     grants[i].uses == 1 ? "" : "s",
                     grants[i].expires_ms != 0 ? "  -  ends on its own" : "");
            const char *revoke = "Revoke";
            int32_t bw = button_width(revoke);
            draw_row(s, gfx_rect_make(row.x, row.y, w - bw - 2 * CARD_PAD, row.h), text,
                     detail, NULL);
            ui_button(s, gfx_rect_make(x + w - CARD_PAD - bw, row.y + row.h / 2 - 15, bw, 30),
                      ID_REVOKE, i, revoke, BUTTON_NORMAL, true);
        }
        y += card.h + 12;
    }
    snprintf(heading, sizeof heading, "What %s did", a->name);
    y = draw_heading(s, x, y, w, heading);
    if (record_count == 0)
        return draw_note(s, x, y, w, "No records in memory. `agents records` and its log "
                         "file have the older ones.") + 12;
    int shown = record_count < RECORDS_SHOWN ? record_count : RECORDS_SHOWN;
    struct gfx_rect card = gfx_rect_make(x, y, w, shown * ROW_H + 8);
    draw_card(s, card);
    for (int i = 0; i < shown; i++) {
        const struct agent_record *r = &records[record_count - 1 - i];   /* newest first */
        struct gfx_rect row = gfx_rect_make(x, y + 4 + i * ROW_H, w, ROW_H);
        if (i > 0)
            draw_separator(s, x + 16, row.y, w - 32);
        char label[200], detail[120], when[TIME_STRING_SIZE] = "no clock";
        snprintf(label, sizeof label, "%s%s%s%s", r->result < 0 ? "Refused: " : "",
                 agent_record_kind_name(r->kind), r->target[0] ? "  " : "", r->target);
        if (r->time != 0) {
            struct date_time dt;
            time_from_unix(r->time, &dt);
            time_format(&dt, when);
        }
        snprintf(detail, sizeof detail, "%s%s%s", when, r->detail[0] ? "  -  " : "",
                 r->detail);
        draw_row(s, gfx_rect_make(row.x, row.y, w, row.h), label, detail, NULL);
    }
    y += card.h + 12;
    return draw_note(s, x, y, w, "Newest first. `agents records NAME` has all of them; "
                     "each agent's log is a chain `security verify` checks.") + 12;
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    y = draw_heading(s, x, y, w, "Agents");
    if (list_error < 0) {
        char text[160];
        snprintf(text, sizeof text, "The agents can't be read: %s.", error_name(list_error));
        y = draw_note(s, x, y, w, text) + 12;
    } else if (agent_count == 0) {
        y = draw_note(s, x, y, w,
                      "No agents act for you. An agent is a program with its own identity "
                      "and no rights until you grant them: `agents make NAME` makes one, "
                      "`agents grant` gives it a folder or a network address.") + 12;
    } else {
        struct gfx_rect card = gfx_rect_make(x, y, w, agent_count * ROW_H + 8);
        draw_card(s, card);
        for (int i = 0; i < agent_count; i++) {
            struct gfx_rect row = gfx_rect_make(x, y + 4 + i * ROW_H, w, ROW_H);
            if (i > 0)
                draw_separator(s, x + 16, row.y, w - 32);
            agent_row(s, row, i);
        }
        anchor_add("Agents", card);
        y += card.h + 12;
    }
    y = draw_note(s, x, y, w,
                  "Ctrl+Alt+Pause pauses every agent at once, whatever is on the screen. "
                  "Pause holds an agent's programs; Stop ends them (the agent and its grants "
                  "stay); Revoke takes a grant back at once.") + 12;
    const struct agent_info *a = find(open_id);
    if (a != NULL)
        y = draw_opened(s, x, y, w, a);
    return y - area.y;
}

static void done(const char *what, const char *name, long result)
{
    if (result < 0)
        app_toast(true, "%s %s: %s.", what, name,
                  result == -EPERM || result == -EACCES
                      ? "only its owner or root may" : error_name((int)result));
    read_all();
    app_redraw();
}

static void activate(int id, int value)
{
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
        app_redraw();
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
    .key = "agents",
    .keywords = "Agents|AI=Agents|Assistant=Agents|Pause=Agents|Stop=Agents|Grants=Agents|"
                "Revoke=Agents|Records=Agents|Permissions=Agents",
    .icon = ICON_AGENTS,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .tick = tick,
};

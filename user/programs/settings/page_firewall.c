/*
 * page_firewall.c - Firewall (under Privacy & Security): what the network
 * may reach on this computer.
 *
 * WHERE IT COMES FROM (NET_FW_* of SYS_NET, src/net/firewall.c)
 *   NET_FW_STATUS   on/off, whether pings are answered, the drop counts,
 *                   where the rules are kept and whether they are saved
 *   NET_FW_RULES    the ports let in, each with Remove
 *   NET_FW_REPORT   (version 2, K422) each adapter's network profile:
 *                   Home or Public
 *   NET_FW_DROPS    the newest drops (from where, to which port, how many
 *                   in a row): "Recently blocked", so a person can see
 *                   what the firewall is doing, not only that it is on
 *   NET_FW_REPORT's rules (K418) G7b's rule model beyond the allowed
 *                   ports: block rules, outgoing rules, rules per app and
 *                   per agent, timed rules - each in words, how much it
 *                   was used and when it ends (an app's use is root's to
 *                   see: the kernel hides it, and the page says so)
 *   NET_GUARD_LIST  the sources the scan and flood guard blocks now
 *   NET_FW_EXPLAIN  "Why?": in or out, TCP, UDP or a ping, a port, an
 *                   address and an app - the kernel's own answer, the
 *                   rule that decided and its words (anyone may ask)
 * Everyone may look; only root may change it (the kernel checks:
 * NET_FW_SET, NET_FW_ADD, NET_FW_REMOVE, NET_FW_RULE_REMOVE and
 * NET_GUARD_UNBLOCK answer -EPERM to anyone else), so for others the
 * switches and buttons are greyed out, the page says why, and "Open as
 * Administrator" starts Settings as root through the system's root
 * dialog (rootwork.c; the kernel's list of root jobs, never a password
 * here). Root may remove any rule, lift a guard block and switch strict
 * mode; ADDING block, outgoing, app and timed rules is still the
 * `firewall` command's (PLAN.md K1041).
 *
 * ADD PORT
 * Root adds a rule in a dialog: TCP or UDP, a port or range, and
 * optionally the one network it may come from. The dialog builds the same
 * text as "firewall allow tcp 22" and checks it with net_fw_rule_parse,
 * so both accept exactly the same rules.
 *
 * THE PICTURE. The rules, the guard's blocks and "Why?" are drawn by
 * firewall_model_section from a struct fw_model_view of plain values, so
 * the self-test draws them from fixed ones and hashes the picture in the
 * dark, light and high-contrast themes (selftest.c test_firewall_view).
 */
#include "settingsapp.h"
#include "sockets.h"

enum { ID_ENABLE = 1, ID_PING, ID_REMOVE, ID_ADD, ID_PROTO, ID_PORT, ID_FROM, ID_OK,
       ID_CANCEL, ID_STRICT, ID_RULE_REMOVE, ID_GUARD_LIFT, ID_EX_DIRECTION, ID_EX_KIND,
       ID_EX_PORT, ID_EX_ADDRESS, ID_EX_APP, ID_EX_ASK, ID_ADMIN };

#define DROPS_SHOWN 6
#define FIELD_TEXT  64
/* At most this many of each list on the page (a choice is 0-255); the
 * rest are named, with the command that lists them. */
#define RULES_SHOWN 64
#define GUARD_SHOWN 16

static struct net_fw_status fw;
static bool have_fw;
static int fw_status_error;
static struct net_fw_rule rules[NET_FW_RULES_MAX];
static int rule_count;
/* NET_FW_REPORT: the record, and the rules after it (version 2). */
static struct {
    struct net_fw_report h;
    struct net_fw_rule2 rules[NET_FW_RULES2_MAX];
} record;
static bool have_record;
/* The rules that aren't "Allowed ports", as shown (fw_rule_is_port). */
static struct net_fw_rule2 others[RULES_SHOWN];
static int other_count, other_more;
static struct net_guard_entry guard[GUARD_SHOWN];
static int guard_count, guard_more;
static char profiles[160];          /* "eth0 Home, wlan0 Public", or ""    */
static struct net_fw_drop drops[DROPS_SHOWN];
static int drop_count;
static bool root;
static char error[120];

/* The Add Port dialog. */
static struct {
    bool open;
    int  protocol;                  /* 0 TCP, 1 UDP */
    char port[FIELD_TEXT], from[FIELD_TEXT];
    char error[160];
} add;

/* "Why?" (NET_FW_EXPLAIN): the question and the kernel's answer. */
static struct {
    int  direction, kind;           /* 0 in / 1 out; 0 TCP / 1 UDP / 2 ping */
    char port[8], address[FIELD_TEXT], app[NET_FW_SUBJECT_MAX];
    int  state;                     /* FW_EXPLAIN_*                          */
    char text[GFX_TEXT_SAFE_SIZE(192) + 64];
} ask = { .port = "22" };

static void read_all(void)
{
    fw_status_error = firewall_status(&fw);
    have_fw = fw_status_error == 0;
    fw.store[sizeof fw.store - 1] = '\0';
    int n = have_fw ? firewall_rules(rules, NET_FW_RULES_MAX) : 0;
    rule_count = n < 0 ? 0 : n > NET_FW_RULES_MAX ? NET_FW_RULES_MAX : n;
    int d = have_fw ? firewall_drops(drops, DROPS_SHOWN) : 0;
    drop_count = d < 0 ? 0 : d > DROPS_SHOWN ? DROPS_SHOWN : d;
    int g = net_guard_list(guard, GUARD_SHOWN);
    guard_count = g < 0 ? 0 : g > GUARD_SHOWN ? GUARD_SHOWN : g;
    guard_more = g > GUARD_SHOWN ? g - GUARD_SHOWN : 0;
    /* Each adapter is judged by its own network (src/net/firewall.h,
     * PROFILES). The rules come after the record's header: their offset
     * and size are the kernel's, checked before anything is read. */
    profiles[0] = '\0';
    other_count = other_more = 0;
    have_record = have_fw && firewall_report(&record, sizeof record) == 0 &&
                  record.h.version >= 2 && record.h.size >= NET_FW_REPORT_SIZE_V2 &&
                  record.h.rule_offset == NET_FW_REPORT_SIZE_V2 &&
                  record.h.rule_size == sizeof(struct net_fw_rule2) &&
                  record.h.rules_written <= NET_FW_RULES2_MAX &&
                  record.h.size >= NET_FW_REPORT_SIZE_V2 +
                                   record.h.rules_written * sizeof(struct net_fw_rule2);
    if (!have_record)
        return;
    for (uint32_t i = 0; i < record.h.rules_written; i++) {
        if (fw_rule_is_port(&record.rules[i]))
            continue;
        if (other_count < RULES_SHOWN)
            others[other_count++] = record.rules[i];
        else
            other_more++;
    }
    /* Rules the record had no room for (never with this buffer). */
    if (record.h.rule_count > record.h.rules_written)
        other_more += (int)((record.h.rule_count < 4096u ? record.h.rule_count : 4096u) -
                            record.h.rules_written);
    if (record.h.adapter_count == 0) {
        strlcpy(profiles, "Public (no network)", sizeof profiles);
        return;
    }
    size_t used = 0;
    for (uint32_t i = 0; i < record.h.adapter_count && i < NET_ADAPTERS_MAX &&
                         used < sizeof profiles; i++) {
        const struct net_fw_adapter_profile *a = &record.h.adapters[i];
        int k = snprintf(profiles + used, sizeof profiles - used, "%s%.8s %s",
                         i == 0 ? "" : ", ", a->ifname,
                         a->profile == NET_FW_PROFILE_HOME ? "Home" : "Public");
        if (k < 0)
            break;
        used += (size_t)k;
    }
}

static void enter(void)
{
    struct account_entry me;
    root = identity(&me) == 0 && me.uid == 0;
    error[0] = '\0';
    read_all();
}

static bool tick(void)
{
    read_all();
    return true;
}

static void result(int err)
{
    if (err == 0)
        error[0] = '\0';
    else if (err == -EPERM)
        strlcpy(error, "Only root may change the firewall.", sizeof error);
    else
        snprintf(error, sizeof error, "That didn't work: %s.", error_name(err));
}

static void view_drops(kui_ui *ui)
{
    part_heading(ui, "Recently blocked");
    if (drop_count == 0) {
        part_note(ui, "Nothing has been blocked since Kovalen started.");
        return;
    }
    part_card_open(ui, "drops");
    uint64_t now = uptime_ms();
    for (int i = 0; i < drop_count; i++) {
        const struct net_fw_drop *d = &drops[i];
        if (i > 0)
            part_line(ui);
        char from[24], label[80], detail[96], ago[48];
        format_ipv4(d->source, from, sizeof from);
        if (d->protocol == NET_FW_PROTO_ICMP)
            snprintf(label, sizeof label, "Ping from %s", from);
        else
            snprintf(label, sizeof label, "%s port %u from %s",
                     d->protocol == NET_FW_PROTO_UDP ? "UDP" : "TCP", d->destination_port,
                     from);
        format_duration(now > d->uptime_ms ? now - d->uptime_ms : 0, ago, sizeof ago);
        snprintf(detail, sizeof detail, "%s ago%s", ago, d->count > 1 ? ", several in a row"
                                                                      : "");
        char count[24];
        snprintf(count, sizeof count, "%u\xC3\x97", d->count);
        part_value(ui, label, detail, count);
    }
    part_close(ui);
}

/* The examples the "Other rules" note gives, without "firewall ": the
 * selftest parses each with net_fw_rule2_parse, as the firewall command
 * does, so a rule it refuses can't be shown again (K1044: the note said
 * "block in with 10.0.0.5", but "with" is for both directions). */
const char *const firewall_rule_examples[2] = {
    "block with 10.0.0.5",
    "allow out tcp 443 app mail",
};

/* The rules, the guard's blocks and "Why?" from plain values (the page
 * fills them from the kernel; the self-test from fixed ones). */
void firewall_model_section(kui_ui *ui, const struct fw_model_view *v)
{
    part_heading(ui, "Other rules");
    part_card_open(ui, "other-rules");
    part_switch(ui, "Apps need a rule to go out", v->strict
                ? "Strict: an installed app without an outgoing allow rule gets nothing out"
                : "An app without outgoing rules uses the network as its app.conf says",
                ID_STRICT, v->strict, v->root);
    for (int i = 0; i < v->rule_count; i++) {
        part_line(ui);
        char label[GFX_TEXT_SAFE_SIZE(NET_FW_RULE2_TEXT_MAX)], detail[200];
        fw_rule_words(&v->rules[i], v->now_ms,
                      !v->root && v->rules[i].subject_kind != NET_FW_SUBJECT_ANY, label,
                      sizeof label, detail, sizeof detail);
        part_action(ui, label, detail, "Remove", ID_RULE_REMOVE, i,
                    v->rules[i].action == NET_FW_BLOCK ? PART_DANGER : PART_NORMAL, v->root);
    }
    if (v->rule_count == 0) {
        part_line(ui);
        part_value(ui, "No block, outgoing, app or timed rules",
                   "Everything not allowed above stays out; programs here may go out", NULL);
    }
    part_close(ui);
    char note[320];
    snprintf(note, sizeof note, "%s%sA block rule wins over every allow rule. New block, "
             "outgoing, app and timed rules are made with the 'firewall' command, as root "
             "('firewall %s', 'firewall %s').",
             v->rule_more > 0 ? "More rules than shown here: 'firewall rules' lists all. " : "",
             v->redacted ? "How much an app's rules were used is root's to see. " : "",
             firewall_rule_examples[0], firewall_rule_examples[1]);
    part_note(ui, note);

    part_heading(ui, "Blocked by the scan guard");
    part_card_open(ui, "guard");
    if (v->guard_count == 0)
        part_value(ui, "Nobody", "A computer that probes many closed ports, or floods this "
                   "one, is blocked here for a while", NULL);
    for (int i = 0; i < v->guard_count; i++) {
        if (i > 0)
            part_line(ui);
        char label[96], detail[160];
        fw_guard_words(&v->guard[i], label, sizeof label, detail, sizeof detail);
        part_action(ui, label, detail, "Lift", ID_GUARD_LIFT, i, PART_NORMAL, v->root);
    }
    part_close(ui);
    if (v->guard_more > 0) {
        snprintf(note, sizeof note, "And %d more: 'firewall guard' lists them all.",
                 v->guard_more);
        part_note(ui, note);
    }

    part_heading(ui, "Why?");
    part_card_open(ui, "explain");
    static const char *const directions[] = { "In", "Out" };
    static const char *const kinds[] = { "TCP", "UDP", "Ping" };
    part_choices(ui, "Direction", v->ex_direction == 0 ? "From another computer to this one"
                                                        : "From this computer to another",
                 ID_EX_DIRECTION, directions, 2, v->ex_direction, true);
    part_line(ui);
    part_choices(ui, "Kind", "What is sent", ID_EX_KIND, kinds, 3, v->ex_kind, true);
    if (v->ex_kind != 2) {
        part_line(ui);
        part_row_open(ui, "Port", v->ex_direction == 0 ? "This computer's port"
                                                        : "The other computer's port");
        kui_field(ui, v->ex_port, .key = kui_key("ctl"), .name = "Port",
                  .placeholder = "e.g. 22", .msg = PM(ID_EX_PORT), .max_length = 5,
                  .width = KUI_FIXED(220));
        part_close(ui);
    }
    part_line(ui);
    part_row_open(ui, "Address", "The other computer");
    kui_field(ui, v->ex_address, .key = kui_key("ctl"), .name = "Address",
              .placeholder = "e.g. 192.168.1.20", .msg = PM(ID_EX_ADDRESS),
              .max_length = FIELD_TEXT - 1, .width = KUI_FIXED(220));
    part_close(ui);
    part_line(ui);
    part_row_open(ui, "App", v->ex_direction == 0 ? "The app that listens (empty: a system "
                                                    "program)"
                                                  : "The app that sends (empty: a system "
                                                    "program)");
    kui_field(ui, v->ex_app, .key = kui_key("ctl"), .name = "App",
              .placeholder = "e.g. mail", .msg = PM(ID_EX_APP),
              .max_length = NET_FW_APP_NAME_MAX, .width = KUI_FIXED(220));
    part_close(ui);
    part_line(ui);
    part_action(ui, "Ask the firewall", "What it would do now, and which rule decides",
                "Explain", ID_EX_ASK, 0, PART_PRIMARY, true);
    part_close(ui);
    if (v->ex_state != FW_EXPLAIN_NONE)
        part_status(ui, v->ex_text, v->ex_state == FW_EXPLAIN_ALLOWED ? DOT_GOOD
                                    : v->ex_state == FW_EXPLAIN_BLOCKED ? DOT_DANGER
                                                                         : DOT_WARNING);
}

static void view_dialog(kui_ui *ui)
{
    if (!add.open)
        return;
    kui_dialog_open(ui, KUI_P(.flags = PAGE_DIALOG_FLAGS, .key = kui_key("add-port"), .msg = PM(ID_CANCEL),
                              .width = KUI_FIXED(420), .gap = 10), "Allow a Port In");
    static const char *const protocols[] = { "TCP", "UDP" };
    kui_row(ui, .key = kui_key("kind"), .width = KUI_GROW, .align_y = KUI_CENTER) {
        kui_text(ui, "Kind", .width = KUI_GROW);
        kui_segmented(ui, .key = kui_key("proto"), .name = "Kind") {
            for (int i = 0; i < 2; i++)
                kui_segment(ui, protocols[i], KUI_KEY_N("seg", (uint64_t)i),
                            .checked = i == add.protocol, .msg = PMC(ID_PROTO, i));
        }
    }
    kui_text(ui, "Port or range", .key = kui_key("port-label"),
             .color = KUI_TOKEN(KUI_C_TEXT_2));
    kui_field(ui, add.port, .key = kui_key("port"), .name = "Port or range",
              .placeholder = "e.g. 22 or 5000-5010", .msg = PM(ID_PORT),
              .max_length = sizeof add.port - 1, .width = KUI_GROW);
    kui_text(ui, "Only from (leave empty: from anywhere)", .key = kui_key("from-label"),
             .color = KUI_TOKEN(KUI_C_TEXT_2));
    kui_field(ui, add.from, .key = kui_key("from"), .name = "Only from",
              .placeholder = "e.g. 192.168.1.0/24", .msg = PM(ID_FROM),
              .max_length = sizeof add.from - 1, .width = KUI_GROW);
    if (add.error[0])
        part_status(ui, add.error, DOT_DANGER);
    kui_text(ui, "Programs listening on that port can then be reached from the network. The "
                 "rule is saved for the next start.", .key = kui_key("note"),
             .flags = KUI_WRAP, .width = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
             .color = KUI_TOKEN(KUI_C_TEXT_3));
    kui_row(ui, .key = kui_key("buttons"), .width = KUI_GROW, .gap = 8, .align_x = KUI_END) {
        kui_button(ui, "Cancel", .key = kui_key("cancel"), .msg = PM(ID_CANCEL));
        kui_button(ui, "Allow", .key = kui_key("ok"), .msg = PM(ID_OK),
                   .variant = KUI_BUTTON_PRIMARY);
    }
    kui_close(ui);
}

static void view(kui_ui *ui)
{
    bool on = have_fw && (fw.flags & NET_FW_ENABLED) != 0;
    bool ping = have_fw && (fw.flags & NET_FW_PING) != 0;
    char line[200];
    if (!have_fw)
        snprintf(line, sizeof line, "The firewall can't be asked: %s",
                 error_name(fw_status_error));
    else if (on)
        snprintf(line, sizeof line, "On%s%s", profiles[0] ? ". Network profile: " : "",
                 profiles);
    else
        strlcpy(line, "Off: the network reaches every program that listens", sizeof line);
    part_hero(ui, ICON_FIREWALL, "Firewall", line,
              !have_fw ? DOT_DANGER : on ? DOT_GOOD : DOT_WARNING);
    if (!have_fw)
        return;

    part_card_open(ui, "switches");
    part_switch(ui, "Firewall", on ? "On: the network reaches only the ports allowed below"
                                   : "Off: the network reaches every program that listens",
                ID_ENABLE, on, root);
    part_line(ui);
    part_switch(ui, "Answer pings", ping ? "Other computers can see this one is there"
                                         : "Pings from the network get no answer",
                ID_PING, ping, root && on);
    part_close(ui);
    if (error[0])
        part_status(ui, error, DOT_DANGER);

    part_heading(ui, "Allowed ports");
    part_card_open(ui, "rules");
    if (rule_count == 0)
        part_value(ui, "Nothing", "Replies to this computer's own connections still come in",
                   NULL);
    for (int i = 0; i < rule_count; i++) {
        if (i > 0)
            part_line(ui);
        char text[NET_FW_RULE_TEXT_MAX];
        net_fw_rule_format(&rules[i], text, sizeof text);
        part_action(ui, text, rules[i].prefix ? "Only from that network" : "From anywhere",
                    "Remove", ID_REMOVE, i, PART_NORMAL, root);
    }
    part_line(ui);
    part_action(ui, "Add Port", "Let the network reach a program that listens on a port",
                "Add Port...", ID_ADD, 0, PART_NORMAL, root);
    part_close(ui);

    view_drops(ui);

    if (have_record) {
        struct fw_model_view v = {
            .root = root, .strict = (fw.flags & NET_FW_STRICT) != 0,
            .redacted = (record.h.flags & NET_FW_REPORT_REDACTED) != 0,
            .rules = others, .rule_count = other_count, .rule_more = other_more,
            .now_ms = record.h.uptime_ms, .guard = guard, .guard_count = guard_count,
            .guard_more = guard_more, .ex_direction = ask.direction, .ex_kind = ask.kind,
            .ex_port = ask.port, .ex_address = ask.address, .ex_app = ask.app,
            .ex_state = ask.state, .ex_text = ask.text,
        };
        firewall_model_section(ui, &v);
    }

    if (!root) {
        part_card_open(ui, "admin");
        part_action(ui, "Change the firewall", "Only root may: Settings opens as "
                    "administrator after the system asks for root's password",
                    "Open as Administrator...", ID_ADMIN, 0, PART_NORMAL, !root_work_busy());
        part_close(ui);
    }

    char counts[3][32], text[400];
    format_count(fw.dropped_tcp, counts[0], sizeof counts[0]);
    format_count(fw.dropped_udp, counts[1], sizeof counts[1]);
    format_count(fw.dropped_icmp, counts[2], sizeof counts[2]);
    snprintf(text, sizeof text,
             "Dropped since start-up: %s connection attempts, %s datagrams, %s pings. "
             "The rules are kept in %s%s.%s",
             counts[0], counts[1], counts[2], fw.store[0] ? fw.store : "memory only",
             (fw.flags & NET_FW_UNSAVED) ? " (not saved yet)" : "",
             root ? " The 'firewall' command makes block, outgoing, app and timed rules."
                  : " Only root can change the firewall (open Settings as administrator, "
                    "or in the Terminal: 'sudo firewall allow tcp 22').");
    part_note(ui, text);

    view_dialog(ui);
}

static void submit_add(void)
{
    char text[FIELD_TEXT * 2 + 16];
    snprintf(text, sizeof text, "%s %s%s%s", add.protocol ? "udp" : "tcp", add.port,
             add.from[0] ? " from " : "", add.from);
    struct net_fw_rule rule;
    if (add.port[0] == '\0' || !net_fw_rule_parse(text, &rule)) {
        strlcpy(add.error, "Give a port (1-65535) or a range like 5000-5010, and, if you "
                "like, a network like 192.168.1.0/24 or one address.", sizeof add.error);
        return;
    }
    int err = firewall_add(&rule);
    if (err == 0) {
        add.open = false;
        error[0] = '\0';
        char shown[NET_FW_RULE_TEXT_MAX];
        net_fw_rule_format(&rule, shown, sizeof shown);
        app_toast(false, "Allowed in: %s.", shown);
    } else if (err == -EEXIST) {
        strlcpy(add.error, "That port is already allowed.", sizeof add.error);
    } else if (err == -ENOSPC) {
        snprintf(add.error, sizeof add.error, "The firewall holds %d rules at most; remove "
                 "one first.", NET_FW_RULES_MAX);
    } else if (err == -EPERM) {
        strlcpy(add.error, "Only root may change the firewall.", sizeof add.error);
    } else {
        snprintf(add.error, sizeof add.error, "That didn't work: %s.", error_name(err));
    }
}

/* "Why?": the question checked here, the answer the kernel's. */
static void explain(void)
{
    struct net_fw_explain q;
    const char *why;
    if (fw_explain_question(ask.direction, ask.kind, ask.port, ask.address, ask.app, &q,
                            &why) < 0) {
        ask.state = FW_EXPLAIN_ERROR;
        strlcpy(ask.text, why, sizeof ask.text);
        return;
    }
    int err = firewall_explain(&q);
    if (err < 0) {
        ask.state = FW_EXPLAIN_ERROR;
        snprintf(ask.text, sizeof ask.text, "The firewall couldn't answer: %s.",
                 error_name(err));
        return;
    }
    char said[GFX_TEXT_SAFE_SIZE(sizeof q.text)];
    q.text[sizeof q.text - 1] = '\0';
    gfx_text_safe(q.text, sizeof q.text, said, sizeof said);   /* names an app */
    /* The kernel's words start with its verdict ("blocked: in tcp 22 ..."). */
    ask.state = q.verdict == NET_FW_VERDICT_ALLOW ? FW_EXPLAIN_ALLOWED : FW_EXPLAIN_BLOCKED;
    strlcpy(ask.text, said, sizeof ask.text);
    if (ask.text[0] >= 'a' && ask.text[0] <= 'z')
        ask.text[0] = (char)(ask.text[0] - 'a' + 'A');
}

/* Settings as administrator (WM_ROOT_RUN_PROGRAM): it opens on its own;
 * this window only hears whether it started. */
static void admin_done(int status)
{
    const char *text = root_work_text(status);
    if (text != NULL)
        app_toast(status != -ECANCELED, "%s", text);
}

static void update(int id, int choice, const struct kui_msg *m)
{
    switch (id) {
    case ID_ENABLE:
        if ((m->value != 0) != ((fw.flags & NET_FW_ENABLED) != 0))
            result(firewall_set(NET_FW_OPT_ENABLED, m->value != 0));
        break;
    case ID_PING:
        if ((m->value != 0) != ((fw.flags & NET_FW_PING) != 0))
            result(firewall_set(NET_FW_OPT_PING, m->value != 0));
        break;
    case ID_REMOVE:
        if (choice >= 0 && choice < rule_count)
            result(firewall_remove(&rules[choice]));
        break;
    case ID_ADD:
        memset(&add, 0, sizeof add);
        add.open = true;
        break;
    case ID_PROTO:
        add.protocol = choice == 1;
        break;
    case ID_PORT:
    case ID_FROM:
        part_text(m, id == ID_PORT ? add.port : add.from, FIELD_TEXT);
        add.error[0] = '\0';
        if (m->value == KUI_EDIT_SUBMIT)
            submit_add();
        break;
    case ID_OK:
        submit_add();
        break;
    case ID_CANCEL:
        add.open = false;
        break;
    case ID_STRICT:
        if ((m->value != 0) != ((fw.flags & NET_FW_STRICT) != 0))
            result(firewall_set(NET_FW_OPT_STRICT, m->value != 0));
        break;
    case ID_RULE_REMOVE:
        if (choice >= 0 && choice < other_count) {
            int err = firewall_rule_remove(others[choice].id);
            result(err == -ENOENT ? 0 : err);   /* gone already (it ran out) */
            if (err == 0)
                app_toast(false, "The rule was removed.");
        }
        break;
    case ID_GUARD_LIFT:
        if (choice >= 0 && choice < guard_count) {
            int err = net_guard_unblock(guard[choice].address);
            result(err == -ENOENT ? 0 : err);   /* its block had ended */
        }
        break;
    case ID_EX_DIRECTION:
        ask.direction = choice == 1;
        ask.state = FW_EXPLAIN_NONE;
        break;
    case ID_EX_KIND:
        ask.kind = choice >= 0 && choice <= 2 ? choice : 0;
        ask.state = FW_EXPLAIN_NONE;
        break;
    case ID_EX_PORT:
    case ID_EX_ADDRESS:
    case ID_EX_APP:
        part_text(m, id == ID_EX_PORT ? ask.port : id == ID_EX_ADDRESS ? ask.address : ask.app,
                  id == ID_EX_PORT ? sizeof ask.port : id == ID_EX_ADDRESS ? sizeof ask.address
                                                                            : sizeof ask.app);
        ask.state = FW_EXPLAIN_NONE;
        if (m->value == KUI_EDIT_SUBMIT)
            explain();
        break;
    case ID_EX_ASK:
        explain();
        break;
    case ID_ADMIN:
        if (root_work_ask(WM_ROOT_RUN_PROGRAM, "/bin/settings security/firewall", false,
                          admin_done) < 0)
            app_toast(true, "Root's dialog can't be asked now.");
        break;
    default:
        break;
    }
    read_all();
}

const struct page page_firewall = {
    .name = "Firewall",
    .key = "security/firewall",
    .aliases = "firewall",
    .keywords = "Firewall|Ports=Allowed ports|Allowed ports|Open port=Allowed ports|"
                "Answer pings|Ping=Answer pings|Add Port|Allow a port=Add Port|"
                "Recently blocked|Blocked=Recently blocked|Dropped=Recently blocked|"
                "Network profile=Firewall|Home network=Firewall|Public network=Firewall|"
                "Other rules|Block rule=Other rules|App rules=Other rules|"
                "Apps need a rule to go out|Strict=Apps need a rule to go out|"
                "Blocked by the scan guard|Scan=Blocked by the scan guard|"
                "Why?|Explain=Why?|Ask the firewall",
    .icon = ICON_FIREWALL,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,    .person_only = true,
};

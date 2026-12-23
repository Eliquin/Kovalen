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
 * Everyone may look; only root may change it (the kernel checks:
 * NET_FW_SET, NET_FW_ADD and NET_FW_REMOVE answer -EPERM to anyone
 * else), so for others the switches and buttons are greyed out and the
 * page says why.
 *
 * ADD PORT
 * Root adds a rule in a dialog: TCP or UDP, a port or range, and
 * optionally the one network it may come from. The dialog builds the same
 * text as "firewall allow tcp 22" and checks it with net_fw_rule_parse,
 * so both accept exactly the same rules. The `firewall` command has the
 * rest of G7b's rule model (rules per program, block and timed rules,
 * explain, audit): the page names it.
 */
#include "settingsapp.h"
#include "sockets.h"

enum { ID_ENABLE = 1, ID_PING, ID_REMOVE, ID_ADD, ID_PROTO, ID_PORT, ID_FROM, ID_OK,
       ID_CANCEL };

#define DROPS_SHOWN 6
#define FIELD_TEXT  64

static struct net_fw_status fw;
static bool have_fw;
static int fw_status_error;
static struct net_fw_rule rules[NET_FW_RULES_MAX];
static int rule_count;
static struct net_fw_report report;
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

static void read_all(void)
{
    fw_status_error = firewall_status(&fw);
    have_fw = fw_status_error == 0;
    fw.store[sizeof fw.store - 1] = '\0';
    int n = have_fw ? firewall_rules(rules, NET_FW_RULES_MAX) : 0;
    rule_count = n < 0 ? 0 : n > NET_FW_RULES_MAX ? NET_FW_RULES_MAX : n;
    int d = have_fw ? firewall_drops(drops, DROPS_SHOWN) : 0;
    drop_count = d < 0 ? 0 : d > DROPS_SHOWN ? DROPS_SHOWN : d;
    /* Each adapter is judged by its own network (src/net/firewall.h,
     * PROFILES). */
    profiles[0] = '\0';
    if (!have_fw || firewall_report(&report, sizeof report) < 0 || report.version < 2 ||
        report.size < NET_FW_REPORT_SIZE_V2)
        return;
    if (report.adapter_count == 0) {
        strlcpy(profiles, "Public (no network)", sizeof profiles);
        return;
    }
    size_t used = 0;
    for (uint32_t i = 0; i < report.adapter_count && i < NET_ADAPTERS_MAX &&
                         used < sizeof profiles; i++) {
        const struct net_fw_adapter_profile *a = &report.adapters[i];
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

    char counts[3][32], text[400];
    format_count(fw.dropped_tcp, counts[0], sizeof counts[0]);
    format_count(fw.dropped_udp, counts[1], sizeof counts[1]);
    format_count(fw.dropped_icmp, counts[2], sizeof counts[2]);
    snprintf(text, sizeof text,
             "Dropped since start-up: %s connection attempts, %s datagrams, %s pings. "
             "The rules are kept in %s%s.%s",
             counts[0], counts[1], counts[2], fw.store[0] ? fw.store : "memory only",
             (fw.flags & NET_FW_UNSAVED) ? " (not saved yet)" : "",
             root ? " The 'firewall' command has rules per program, blocks, timed rules "
                    "and 'firewall explain'."
                  : " Only root can change the firewall (log in as root, or in the "
                    "Terminal: 'sudo firewall allow tcp 22').");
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
                "Network profile=Firewall|Home network=Firewall|Public network=Firewall",
    .icon = ICON_FIREWALL,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,    .person_only = true,
};

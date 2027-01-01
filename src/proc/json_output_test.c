/*
 * json_output_test.c - the shell commands' --json on Kovalen (K1785,
 * docs/JSON_OUTPUT.md): ps, df, disk (list, jobs), log, sensors, netstat,
 * ifconfig and service each run with --json, their standard output and
 * standard error kept apart, and the output checked by /bin/jsoncheck -
 * one whole JSON object (RFC 8259, read strictly) with the keys the
 * document promises.
 *
 * The rules checked besides the keys:
 *   - the same permissions as the text: an account that is not root gets
 *     no MAC address from ifconfig (null, as the text's "(root only)"),
 *     only its own sockets from netstat ("scope": "own_account"), and
 *     log's refusal - a whole object with "ok": false, exit 1;
 *   - a failure is whole JSON too: "ok": false, the reason in "errors",
 *     the line on standard error, exit 1 (service without initk: the test
 *     kernel runs none; initk_run_test.c runs it with initk);
 *   - a wrong command line leaves standard output EMPTY, exit 2: never
 *     half an object (command_usage drops the object begun);
 *   - --json never on a form that changes something (disk delete,
 *     service stop) or has no JSON form (net status).
 */
#include "proc/json_run_test.h"
#include "test/ktest.h"

#define KEYS(...) ((const char *const[]){ __VA_ARGS__, NULL })

static struct cred root(void) { return CRED_ROOT; }
static struct cred user(void) { return CRED_USER; }

/* Runs argv as `who`; true when it ended with `code` and its output has
 * `keys`. Says what it got when not. */
static bool run_json(struct cred who, const char *const *argv, size_t argc, int code,
                     const char *const *keys, struct json_run *r)
{
    json_run(&who, argv, argc, r);
    if (r->out == NULL || r->err == NULL)
        return false;
    bool ok = r->code == code;
    if (!ok)
        kprintf("%s --json: exit %d, not %d; stderr:\n%s\n", argv[0], r->code, code, r->err);
    if (ok && json_run_check(r->out, keys) != 0)
        ok = false;
    return ok;
}

#define RUN_JSON(who, code, keys, ...) ({                                    \
    const char *argv_[] = { __VA_ARGS__ };                                   \
    run_json(who, argv_, sizeof argv_ / sizeof argv_[0], code, keys, &r);    \
})

#define ENVELOPE "command", "version", "errors", "ok"

KTEST(ps_df_log_and_sensors_give_their_documented_json)
{
    struct json_run r = { 0 };
    KCHECK(RUN_JSON(root(), 0, KEYS(ENVELOPE, "programs", "pid", "parent", "user", "name",
                                    "state", "memory_bytes", "handles", "threads", "cpu_ms",
                                    "started_ms", "service", "foreground", "system",
                                    "summary", "context_switches", "processors"),
                    "ps", "--json"));
    KCHECK(r.out != NULL && strstr(r.out, "{\"command\":\"ps\",\"version\":1,") == r.out);
    KCHECK(r.out != NULL && strstr(r.out, "\"ok\":true}\n") != NULL);
    json_run_free(&r);

    KCHECK(RUN_JSON(root(), 0, KEYS(ENVELOPE, "kernel_threads", "kernel_threads_total", "id",
                                    "cpu"),
                    "ps", "-k", "--json"));
    json_run_free(&r);

    KCHECK(RUN_JSON(root(), 0, KEYS(ENVELOPE, "mounts", "path", "bind", "type", "total_bytes",
                                    "used_bytes", "free_bytes", "device", "label",
                                    "read_only", "cut"),
                    "df", "--json"));
    KCHECK(r.out != NULL && strstr(r.out, "\"path\":\"/tmp\"") != NULL);
    json_run_free(&r);

    KCHECK(RUN_JSON(root(), 0, KEYS(ENVELOPE, "lines", "boot_lost"), "log", "--json"));
    json_run_free(&r);
    KCHECK(RUN_JSON(root(), 0, KEYS(ENVELOPE, "lines"), "log", "--json", "problems"));
    json_run_free(&r);

    KCHECK(RUN_JSON(root(), 0, KEYS(ENVELOPE, "firmware", "processor", "fans", "read",
                                    "controlled_by", "acpi_read", "acpi_fan"),
                    "sensors", "--json"));
    json_run_free(&r);
}

/* The same permissions as the text: log is root's; its refusal to
 * another account is whole JSON with the reason, and exit 1. */
KTEST(json_shows_another_account_no_more_than_the_text)
{
    struct json_run r = { 0 };
    KCHECK(RUN_JSON(user(), 1, KEYS(ENVELOPE, "message"), "log", "--json"));
    KCHECK(r.out != NULL && strstr(r.out, "\"ok\":false}\n") != NULL);
    KCHECK(r.out != NULL && strstr(r.out, "\"lines\"") == NULL);
    KCHECK(r.err != NULL && strstr(r.err, "only root") != NULL);
    json_run_free(&r);

    /* The MAC: root sees QEMU's fixed one, another account null. */
    KCHECK(RUN_JSON(root(), 0, KEYS(ENVELOPE, "mac", "mac_hidden"), "ifconfig", "--json"));
    KCHECK(r.out != NULL && strstr(r.out, "\"mac\":\"52:54:00:12:34:56\"") != NULL);
    json_run_free(&r);
    KCHECK(RUN_JSON(user(), 0, KEYS(ENVELOPE, "mac", "mac_hidden"), "ifconfig", "--json"));
    KCHECK(r.out != NULL && strstr(r.out, "\"mac\":null") != NULL &&
           strstr(r.out, "\"mac_hidden\":true") != NULL);
    KCHECK(r.out != NULL && strstr(r.out, "52:54:00:12:34:56") == NULL);
    json_run_free(&r);

    /* The sockets: what the list is, said. */
    KCHECK(RUN_JSON(root(), 0, KEYS(ENVELOPE, "sockets", "scope", "cut"), "netstat", "--json"));
    KCHECK(r.out != NULL && strstr(r.out, "\"scope\":\"all_accounts\"") != NULL);
    json_run_free(&r);
    KCHECK(RUN_JSON(user(), 0, KEYS(ENVELOPE, "sockets", "scope"), "netstat", "--json"));
    KCHECK(r.out != NULL && strstr(r.out, "\"scope\":\"own_account\"") != NULL);
    json_run_free(&r);
}

KTEST(disk_ifconfig_netstat_and_service_give_their_documented_json)
{
    struct json_run r = { 0 };
    KCHECK(RUN_JSON(root(), 0, KEYS(ENVELOPE, "disks", "name", "model", "bus", "bytes",
                                    "table", "read_only", "read_only_reason", "holds_home",
                                    "busy", "unwritten_bytes", "note"),
                    "disk", "--json", "list"));
    json_run_free(&r);
    KCHECK(RUN_JSON(root(), 0, KEYS(ENVELOPE, "jobs"), "disk", "--json", "jobs"));
    json_run_free(&r);

    KCHECK(RUN_JSON(root(), 0, KEYS(ENVELOPE, "state", "network_off", "adapters", "name",
                                    "description", "pci", "driver", "link_up", "speed_mbps",
                                    "full_duplex", "mac", "ipv4", "prefix_length", "gateway",
                                    "dns_server", "dhcp", "lease_seconds", "rx_bytes",
                                    "tx_bytes", "dns", "adapters_without_driver",
                                    "wifi_without_driver"),
                    "ifconfig", "--json"));
    KCHECK(r.out != NULL && strstr(r.out, "\"driver\":\"e1000\"") != NULL);
    json_run_free(&r);

    KCHECK(RUN_JSON(root(), 0, KEYS(ENVELOPE, "sockets", "scope", "cut"),
                    "netstat", "--json", "-l", "-t"));
    json_run_free(&r);

    /* No initk in the test kernel: a failure, said whole. */
    KCHECK(RUN_JSON(root(), 1, KEYS(ENVELOPE, "message", "errno"), "service", "--json"));
    KCHECK(r.out != NULL && strstr(r.out, "initk is not running") != NULL &&
           strstr(r.out, "\"ok\":false}\n") != NULL);
    KCHECK(r.err != NULL && strstr(r.err, "initk is not running") != NULL);
    json_run_free(&r);
    KCHECK(RUN_JSON(root(), 1, KEYS(ENVELOPE, "message"), "service", "--json", "status",
                    "netk"));
    json_run_free(&r);
}

/* A wrong command line, or --json where it doesn't belong: exit 2 and
 * standard output empty - never half an object. */
KTEST(json_refusals_leave_standard_output_empty)
{
    static const char *const lines[][5] = {
        { "ps", "--json", "-q" },
        { "df", "--json", "/tmp" },
        { "log", "--json", "everything" },
        { "sensors", "--json", "fan" },
        { "disk", "--json", "delete", "sata0p1" },        /* a change: never JSON */
        { "disk", "--json", "format", "sata0p1" },
        { "netstat", "--json", "-q" },
        { "ifconfig", "--json", "status" },               /* net status: its own form */
        { "ifconfig", "--json", "off" },
        { "service", "--json", "stop", "netk" },          /* a change */
        { "service", "--json", "log", "netk" },
        { "service", "--json", "status", "../netk" },     /* not a name */
    };
    for (size_t i = 0; i < sizeof lines / sizeof lines[0]; i++) {
        size_t argc = 0;
        while (argc < 5 && lines[i][argc] != NULL)
            argc++;
        struct json_run r;
        struct cred who = CRED_ROOT;
        json_run(&who, lines[i], argc, &r);
        bool empty = r.out != NULL && r.out[0] == '\0';
        bool said = r.err != NULL && r.err[0] != '\0';
        if (r.code != 2 || !empty || !said)
            kprintf("%s %s %s: exit %d, stdout \"%s\"\n", lines[i][0], lines[i][1],
                    lines[i][2], r.code, r.out != NULL ? r.out : "?");
        KCHECK_EQ(r.code, 2);
        KCHECK(empty);
        KCHECK(said);
        json_run_free(&r);
    }
}

/* Each new --json's own self-test (netstat, ifconfig, service are not in
 * commands_test.c's list: they live in user/programs). */
KTEST(netstat_ifconfig_and_service_pass_their_selftests)
{
    static const char *const names[] = { "netstat", "ifconfig", "service" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        const char *argv[] = { names[i], "--selftest" };
        struct json_run r;
        struct cred who = CRED_ROOT;
        json_run(&who, argv, 2, &r);
        if (r.code != 0)
            kprintf("%s --selftest: %d\n%s%s\n", names[i], r.code,
                    r.out != NULL ? r.out : "", r.err != NULL ? r.err : "");
        KCHECK_EQ(r.code, 0);
        json_run_free(&r);
    }
}

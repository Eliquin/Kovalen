/*
 * netstat - the sockets: who talks to whom, in what state. Root sees
 * every socket in the system; any other account only its own account's
 * (K410, the connection log's rule).
 *
 *   netstat          all sockets you may see
 *   netstat -l       only those listening (servers)
 *   netstat -t / -u  only TCP / only UDP
 *   netstat -v       also bytes, retransmissions, round-trip time, window
 *
 *   netstat --json   the same list as one JSON object (K1790; the keys:
 *                    docs/JSON_OUTPUT.md), with the -l/-t/-u filters
 *
 * The list is SYS_SOCKET's SOCKET_LIST (struct socket_info). A socket
 * whose program has closed it but which TCP still has to finish (sending
 * the last data, TIME_WAIT) shows "-" as its program (JSON: "pid": null,
 * "orphan": true). The JSON carries exactly what the text shows to the
 * same caller (the same call; -v's counters always, as they are this
 * caller's to see with -v) and never the socket's account id, which the
 * text does not show either.
 */
#include "command.h"
#include "sockets.h"

static struct command c = {
    .name = "netstat",
    .usage = "netstat [-l] [-t | -u] [-v]",
    .about = "The sockets: who talks to whom, in what state. Root sees every socket,\n"
             "another account only its own account's.\n"
             "  -l   only those listening (servers)\n"
             "  -t   only TCP;  -u   only UDP\n"
             "  -v   also bytes, retransmissions, round-trip time, window",
    .options = COMMAND_JSON,
};

struct filter {
    bool listening, tcp, udp, verbose;
};

static bool wanted(const struct filter *f, const struct socket_info *s)
{
    if (f->tcp && s->type != SOCKET_STREAM)
        return false;
    if (f->udp && s->type != SOCKET_DATAGRAM)
        return false;
    if (f->listening && s->state != SOCKET_STATE_LISTEN && s->state != SOCKET_STATE_BOUND)
        return false;
    return true;
}

static void print_one(const struct filter *f, const struct socket_info *s)
{
    char local[24], remote[24], pid[16];
    socket_format_address(&s->local, local);
    if (s->remote.address == 0 && s->remote.port == 0)
        strlcpy(remote, "*", sizeof remote);
    else
        socket_format_address(&s->remote, remote);
    if (s->local.address == 0)
        snprintf(local, sizeof local, "*:%u", s->local.port);
    if (s->flags & SOCKET_INFO_ORPHAN)
        strlcpy(pid, "-", sizeof pid);
    else
        snprintf(pid, sizeof pid, "%ld", (long)s->pid);
    printf("%-4s %-21s %-21s %-12s %6u %6u  %s\n", s->type == SOCKET_STREAM ? "tcp" : "udp",
           local, remote, socket_state_name(s->state), s->receive_queue, s->send_queue, pid);
    if (f->verbose && s->type == SOCKET_STREAM && s->state != SOCKET_STATE_LISTEN)
        printf("     in %lu B, out %lu B, %u retransmitted, rtt %u ms, cwnd %u B\n",
               (unsigned long)s->bytes_received, (unsigned long)s->bytes_sent, s->retransmits,
               s->rtt_ms, s->cwnd);
}

/* "ESTABLISHED" -> "established": JSON values are snake_case words. */
static void state_key(uint32_t state, char *out, size_t size)
{
    const char *name = socket_state_name(state);
    size_t i = 0;
    for (; name[i] != '\0' && i + 1 < size; i++)
        out[i] = name[i] >= 'A' && name[i] <= 'Z' ? (char)(name[i] - 'A' + 'a') : name[i];
    out[i] = '\0';
    if (strcmp(out, "?") == 0)
        strlcpy(out, "unknown", size);
}

static void ipv4_text(uint32_t a, char *out, size_t size)
{
    snprintf(out, size, "%u.%u.%u.%u", a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
}

static void json_one(const struct socket_info *s)
{
    char text[24];
    json_object(&c, NULL);
    json_string(&c, "protocol", s->type == SOCKET_STREAM ? "tcp" : "udp");
    ipv4_text(s->local.address, text, sizeof text);
    json_string(&c, "local_address", text);         /* "0.0.0.0": every address */
    json_uint(&c, "local_port", s->local.port);
    if (s->remote.address == 0 && s->remote.port == 0) {
        json_null(&c, "remote_address");
        json_null(&c, "remote_port");
    } else {
        ipv4_text(s->remote.address, text, sizeof text);
        json_string(&c, "remote_address", text);
        json_uint(&c, "remote_port", s->remote.port);
    }
    state_key(s->state, text, sizeof text);
    json_string(&c, "state", text);
    json_uint(&c, "receive_queue_bytes", s->receive_queue);
    json_uint(&c, "send_queue_bytes", s->send_queue);
    bool orphan = (s->flags & SOCKET_INFO_ORPHAN) != 0;
    if (orphan)
        json_null(&c, "pid");
    else
        json_int(&c, "pid", s->pid);
    json_bool(&c, "orphan", orphan);
    json_uint(&c, "received_bytes", s->bytes_received);
    json_uint(&c, "sent_bytes", s->bytes_sent);
    if (s->type == SOCKET_STREAM) {
        json_uint(&c, "retransmits", s->retransmits);
        json_uint(&c, "rtt_ms", s->rtt_ms);
        json_uint(&c, "cwnd_bytes", s->cwnd);
    }
    json_end_object(&c);
}

static int selftest(void)
{
    int failures = 0;
    static char out[65536];
    const char *plain[] = { "netstat" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Prot") && command_contains(out, "State"),
                  "the table");
    const char *json[] = { "netstat", "--json", "-t" };
    int r = command_run_capture(json, 3, out, sizeof out);
    COMMAND_CHECK(failures, r == 0 && command_json_whole(out) &&
                            command_contains(out, "{\"command\":\"netstat\",\"version\":1,") &&
                            command_contains(out, "\"sockets\":[") &&
                            command_contains(out, "\"scope\":\"") &&
                            command_contains(out, "\"ok\":true}"),
                  "--json");
    const char *bad[] = { "netstat", "--json", "-q" };
    COMMAND_CHECK(failures, command_run_capture(bad, 3, out, sizeof out) == 2 &&
                            !command_contains(out, "{\"command\""),
                  "a wrong option: exit 2 and no half object");
    printf("netstat selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    struct filter f = { 0 };
    for (int i = 1; i < argc; i++) {
        for (const char *p = argv[i][0] == '-' ? argv[i] + 1 : "?"; *p; p++) {
            if (*p == 'l')      f.listening = true;
            else if (*p == 't') f.tcp = true;
            else if (*p == 'u') f.udp = true;
            else if (*p == 'v') f.verbose = true;
            else if (*p != 'a') {
                if (c.json)
                    return command_usage(&c, "no option %s", argv[i]);
                printf("usage: netstat [-l] [-t | -u] [-v] [--json]\n");
                return 2;
            }
        }
    }
    long count = socket_list(NULL, 0);
    if (count < 0) {
        if (c.json) {
            command_error(&c, (int)count, "can't list the sockets: %s", error_name((int)-count));
            return command_end(&c);
        }
        printf("netstat: %s\n", error_name((int)-count));
        return 1;
    }
    size_t room = (size_t)count + 16;           /* more may appear meanwhile */
    struct socket_info *list = calloc(room, sizeof *list);
    if (list == NULL) {
        if (c.json) {
            command_error(&c, -ENOMEM, "out of memory");
            return command_end(&c);
        }
        printf("netstat: out of memory\n");
        return 1;
    }
    long total = socket_list(list, room);
    if (total < 0) {
        /* Said, never shown as "no sockets" (K1790). */
        if (c.json)
            command_error(&c, (int)total, "can't list the sockets: %s",
                          error_name((int)-total));
        else
            printf("netstat: %s\n", error_name((int)-total));
        free(list);
        return c.json ? command_end(&c) : 1;
    }
    size_t shown = (size_t)total < room ? (size_t)total : room;
    /* Say what the list is: another account's sockets are left out, not
     * missing (K410). */
    struct account_entry me;
    bool own_only = identity(&me) != 0 || me.uid != 0;
    if (c.json) {
        json_array(&c, "sockets");
        for (size_t i = 0; i < shown; i++)
            if (wanted(&f, &list[i]))
                json_one(&list[i]);
        json_end_array(&c);
        json_string(&c, "scope", own_only ? "own_account" : "all_accounts");
        json_bool(&c, "cut", (size_t)total > room);
        free(list);
        return command_end(&c);
    }
    printf("%-4s %-21s %-21s %-12s %6s %6s  %s\n", "Prot", "Local", "Remote", "State", "Recv-Q",
           "Send-Q", "PID");
    size_t printed = 0;
    for (size_t i = 0; i < shown; i++) {
        if (!wanted(&f, &list[i]))
            continue;
        print_one(&f, &list[i]);
        printed++;
    }
    if (printed == 0)
        printf("(no sockets)\n");
    if ((size_t)total > room)
        printf("(%ld more opened while listing: not shown)\n", total - (long)room);
    if (own_only)
        printf("(your account's sockets only: root sees every account's)\n");
    free(list);
    return 0;
}

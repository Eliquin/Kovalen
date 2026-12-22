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
 * The list is SYS_SOCKET's SOCKET_LIST (struct socket_info). A socket
 * whose program has closed it but which TCP still has to finish (sending
 * the last data, TIME_WAIT) shows "-" as its program.
 */
#include "kovalen.h"
#include "sockets.h"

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

int main(int argc, char **argv)
{
    struct filter f = { 0 };
    for (int i = 1; i < argc; i++) {
        for (const char *p = argv[i][0] == '-' ? argv[i] + 1 : "?"; *p; p++) {
            if (*p == 'l')      f.listening = true;
            else if (*p == 't') f.tcp = true;
            else if (*p == 'u') f.udp = true;
            else if (*p == 'v') f.verbose = true;
            else if (*p != 'a') {
                printf("usage: netstat [-l] [-t | -u] [-v]\n");
                return 2;
            }
        }
    }
    long count = socket_list(NULL, 0);
    if (count < 0) {
        printf("netstat: %s\n", error_name((int)-count));
        return 1;
    }
    size_t room = (size_t)count + 16;           /* more may appear meanwhile */
    struct socket_info *list = calloc(room, sizeof *list);
    if (list == NULL)
        return 1;
    long total = socket_list(list, room);
    size_t shown = total < 0 ? 0 : (size_t)total < room ? (size_t)total : room;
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
    /* Say what the list is: another account's sockets are left out, not
     * missing (K410). */
    struct account_entry me;
    if (identity(&me) == 0 && me.uid != 0)
        printf("(your account's sockets only: root sees every account's)\n");
    free(list);
    return 0;
}

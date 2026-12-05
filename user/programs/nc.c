/*
 * nc - netcat: a raw TCP conversation (also the shell's `netcat`).
 *
 *   nc HOST PORT           connect; what you type goes there, what comes
 *                          back is shown
 *   nc -l PORT             wait for one connection, then the same
 *   options:  -w SECONDS   give up connecting after that long (default 10)
 *             -s TEXT      send TEXT (\r \n \t \\ understood), close our
 *                          side, show everything the other end sends -
 *                          no keyboard (scripts: nc -s "GET / HTTP/1.0\r\n\r\n" host 80)
 *             -c           end typed lines with CR LF (what HTTP, SMTP... want)
 *
 * Lines are sent when Enter is pressed. Ctrl+D on an empty line closes
 * our side (the other end sees "end of stream"); the program ends when
 * the other end closes. Ctrl+C stops it.
 *
 * Why it polls the keyboard: a program can wait for sockets with
 * handle_wait, but the keyboard isn't a handle - so the loop waits up
 * to 50 ms for keys (console_read_timeout), then looks at the socket.
 */
#include "kovalen.h"
#include "sockets.h"
#include "dns.h"

#define LINE_MAX    1024

struct session {
    int s;
    bool crlf;
    bool sent_end;
    char line[LINE_MAX];
    size_t length;
};

/* "\r\n" escapes in -s TEXT. */
static size_t unescape(const char *in, char *out, size_t size)
{
    size_t n = 0;
    for (; *in && n + 1 < size; in++) {
        if (*in != '\\' || in[1] == '\0') {
            out[n++] = *in;
            continue;
        }
        in++;
        out[n++] = *in == 'r' ? '\r' : *in == 'n' ? '\n' : *in == 't' ? '\t' : *in;
    }
    out[n] = '\0';
    return n;
}

/* Show what arrived; false when the other end has closed. */
static bool pump_socket(struct session *k)
{
    char buffer[4096];
    for (;;) {
        long n = socket_recv(k->s, buffer, sizeof buffer);
        if (n == -EAGAIN)
            return true;
        if (n == 0)
            return false;
        if (n < 0) {
            printf("\nnc: %s\n", error_name((int)-n));
            return false;
        }
        console_write(buffer, (size_t)n);
    }
}

static void send_line(struct session *k)
{
    if (k->crlf)
        k->line[k->length++] = '\r';
    k->line[k->length++] = '\n';
    socket_setopt(k->s, SOCKET_OPT_NONBLOCK, 0);
    long sent = socket_send_all(k->s, k->line, k->length);
    socket_setopt(k->s, SOCKET_OPT_NONBLOCK, 1);
    if (sent < 0)
        printf("nc: sending failed: %s\n", error_name((int)-sent));
    k->length = 0;
}

/* Keys typed: echo them, edit with Backspace, send on Enter. */
static void handle_keys(struct session *k, const char *keys, long count)
{
    for (long i = 0; i < count; i++) {
        char c = keys[i];
        if (c == '\r' || c == '\n') {
            console_write("\n", 1);
            send_line(k);
        } else if (c == 4 && k->length == 0 && !k->sent_end) {        /* Ctrl+D */
            socket_shutdown(k->s, SOCKET_SHUT_WRITE);
            k->sent_end = true;
            printf("[sent end of stream]\n");
        } else if ((c == 8 || c == 127) && k->length > 0) {
            k->length--;
            console_write("\b \b", 3);
        } else if ((unsigned char)c >= ' ' && c != 127 && k->length < LINE_MAX - 2) {
            k->line[k->length++] = c;
            console_write(&c, 1);
        }
    }
}

static int converse(int s, bool crlf)
{
    struct session k = { .s = s, .crlf = crlf };
    socket_setopt(s, SOCKET_OPT_NONBLOCK, 1);
    for (;;) {
        if (!pump_socket(&k))
            break;
        char keys[64];
        long n = console_read_timeout(keys, sizeof keys, 50);
        if (n < 0)
            break;                              /* killed, or the window closed */
        handle_keys(&k, keys, n);
    }
    printf("\n[connection closed]\n");
    return 0;
}

/* -s TEXT: send, close our side, show the reply until the end. */
static int scripted(int s, const char *text)
{
    static char data[4096];
    size_t n = unescape(text, data, sizeof data);
    if (socket_send_all(s, data, n) < 0)
        return 1;
    socket_shutdown(s, SOCKET_SHUT_WRITE);
    socket_setopt(s, SOCKET_OPT_RECV_TIMEOUT, 30000);
    for (;;) {
        long got = socket_recv(s, data, sizeof data);
        if (got == 0)
            return 0;
        if (got < 0) {
            printf("\nnc: %s\n", got == -EAGAIN ? "no answer for 30 s" : error_name((int)-got));
            return 1;
        }
        console_write(data, (size_t)got);
    }
}

static int listen_once(uint16_t port)
{
    int l = tcp_listen(port, 1);
    if (l < 0) {
        printf("nc: can't listen on port %u: %s%s\n", port, error_name(-l),
               l == -EACCES ? " (ports below 1024 are root's)" : "");
        return -1;
    }
    printf("nc: listening on port %u...\n", port);
    socket_firewall_warning(l, "nc");
    struct socket_address peer;
    int s = socket_accept(l, &peer);
    handle_close(l);
    if (s < 0) {
        printf("nc: %s\n", error_name(-s));
        return -1;
    }
    char text[24];
    socket_format_address(&peer, text);
    printf("nc: connection from %s\n", text);
    return s;
}

int main(int argc, char **argv)
{
    bool listen = false, crlf = false;
    const char *script = NULL, *host = NULL, *port_text = NULL;
    int64_t wait_s = 10, port;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-l") == 0)
            listen = true;
        else if (strcmp(argv[i], "-c") == 0)
            crlf = true;
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc)
            script = argv[++i];
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc && parse_int(argv[i + 1], &wait_s))
            i++;
        else if (!listen && host == NULL && argv[i][0] != '-')
            host = argv[i];
        else if (port_text == NULL && argv[i][0] != '-')
            port_text = argv[i];
        else
            port_text = NULL, argc = 0;
    }
    if (argc == 0 || port_text == NULL || !parse_int(port_text, &port) || port < 1 ||
        port > 65535 || wait_s < 1 || wait_s > 3600) {
        printf("usage: nc [-c] [-w SECONDS] [-s TEXT] HOST PORT    connect\n"
               "       nc [-c] -l PORT                             wait for one connection\n");
        return 2;
    }
    int s;
    if (listen) {
        s = listen_once((uint16_t)port);
    } else {
        s = tcp_connect(host, (uint16_t)port, (uint64_t)wait_s * 1000);
        if (s < 0)
            printf("nc: can't connect to %s port %ld: %s\n", host, (long)port, dns_error_text(s));
        else if (script == NULL)
            printf("nc: connected to %s port %ld (Ctrl+D: close our side, Ctrl+C: quit)\n",
                   host, (long)port);
    }
    if (s < 0)
        return 1;
    int code = script ? scripted(s, script) : converse(s, crlf);
    handle_close(s);
    return code;
}

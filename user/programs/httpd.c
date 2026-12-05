/*
 * httpd - a small web server: serves the files of one folder.
 *
 *   httpd [PORT [FOLDER]]      default port 8080, the current folder
 *   options:  -n COUNT         stop after COUNT requests (tests)
 *
 * GET and HEAD of files ("/notes.txt" is FOLDER/notes.txt) and plain
 * folder listings, over HTTP/1.0 and 1.1, one request per connection
 * (Connection: close). Ports below 1024 (80) need root.
 *
 * It serves one client at a time, and every client gets a deadline - 10
 * seconds to send its request, 30 seconds of silence while we send - so
 * a client that connects and says nothing (or reads nothing) can delay
 * the next ones but never stop the server. Paths are checked before any
 * file is opened: no "..", no backslashes or control bytes, so nothing
 * outside FOLDER can be reached.
 */
#include "learnos.h"
#include "sockets.h"

#define REQUEST_MAX         4096
#define REQUEST_TIMEOUT_MS  10000
#define SEND_TIMEOUT_MS     30000
#define CHUNK               16384

static const char *folder = ".";

struct request {
    char method[8];
    char path[FILE_PATH_MAX];
};

/* Read the request head (up to the empty line), at most REQUEST_MAX
 * bytes, within REQUEST_TIMEOUT_MS in all. */
static bool read_request(int s, char *head, size_t size)
{
    size_t have = 0;
    uint64_t deadline = uptime_ms() + REQUEST_TIMEOUT_MS;
    while (have + 1 < size) {
        uint64_t now = uptime_ms();
        if (now >= deadline)
            return false;
        socket_setopt(s, SOCKET_OPT_RECV_TIMEOUT, deadline - now);
        long n = socket_recv(s, head + have, size - 1 - have);
        if (n <= 0)
            return false;
        have += (size_t)n;
        head[have] = '\0';
        if (strstr(head, "\r\n\r\n") || strstr(head, "\n\n"))
            return true;
    }
    return false;
}

/* "%41" -> 'A'; false for bad escapes or a decoded NUL. */
static bool url_decode(const char *in, size_t length, char *out, size_t size)
{
    size_t n = 0;
    for (size_t i = 0; i < length; i++) {
        char c = in[i];
        if (c == '%') {
            int hi, lo;
            if (i + 2 >= length)
                return false;
            char h = in[i + 1], l = in[i + 2];
            hi = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10
               : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
            lo = l >= '0' && l <= '9' ? l - '0' : l >= 'a' && l <= 'f' ? l - 'a' + 10
               : l >= 'A' && l <= 'F' ? l - 'A' + 10 : -1;
            if (hi < 0 || lo < 0 || (hi == 0 && lo == 0))
                return false;
            c = (char)(hi * 16 + lo);
            i += 2;
        }
        if (n + 1 >= size)
            return false;
        out[n++] = c;
    }
    out[n] = '\0';
    return true;
}

/* A path we may serve: absolute, no "..", no backslash or control bytes. */
static bool safe_path(const char *path)
{
    if (path[0] != '/')
        return false;
    for (const char *p = path; *p; p++) {
        if ((unsigned char)*p < ' ' || *p == '\\' || *p == 0x7F)
            return false;
        if (p[0] == '/' && p[1] == '.' && p[2] == '.' && (p[3] == '/' || p[3] == '\0'))
            return false;
    }
    return true;
}

static bool parse_request(char *head, struct request *r)
{
    char *space = strchr(head, ' ');
    if (space == NULL || space - head >= (long)sizeof r->method)
        return false;
    memcpy(r->method, head, (size_t)(space - head));
    r->method[space - head] = '\0';
    char *target = space + 1;
    char *end = strchr(target, ' ');
    if (end == NULL || strncmp(end + 1, "HTTP/1.", 7) != 0)
        return false;
    char *query = memchr(target, '?', (size_t)(end - target));
    size_t length = (size_t)((query ? query : end) - target);
    return url_decode(target, length, r->path, sizeof r->path) && safe_path(r->path);
}

static void send_text(int s, int status, const char *reason, const char *body)
{
    char head[256];
    size_t n = snprintf(head, sizeof head,
                        "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %lu\r\n"
                        "Connection: close\r\nServer: LearnOS-httpd\r\n\r\n",
                        status, reason, (unsigned long)strlen(body));
    socket_send_all(s, head, n);
    socket_send_all(s, body, strlen(body));
}

static const char *content_type(const char *path)
{
    const char *dot = strrchr(path, '.');
    if (dot == NULL)
        return "application/octet-stream";
    if (strcmp(dot, ".html") == 0 || strcmp(dot, ".htm") == 0)
        return "text/html";
    if (strcmp(dot, ".txt") == 0 || strcmp(dot, ".c") == 0 || strcmp(dot, ".h") == 0 ||
        strcmp(dot, ".md") == 0 || strcmp(dot, ".conf") == 0)
        return "text/plain";
    if (strcmp(dot, ".png") == 0)
        return "image/png";
    if (strcmp(dot, ".bmp") == 0)
        return "image/bmp";
    return "application/octet-stream";
}

static void send_listing(int s, const char *full, const char *path, bool head_only)
{
    int d = file_open(full, FILE_READ | FILE_DIRECTORY);
    if (d < 0) {
        send_text(s, 403, "Forbidden", "can't list that folder\n");
        return;
    }
    char *page = malloc(32768);
    size_t n = snprintf(page, 32768, "Index of %s\n\n", path);
    struct file_entry e;
    while (n < 32000 && dir_read(d, &e) > 0)
        n += snprintf(page + n, 32768 - n, "%s%s\n", e.name, e.type == FILE_TYPE_DIR ? "/" : "");
    handle_close(d);
    if (n > 32767)
        n = 32767;
    page[n] = '\0';
    if (head_only)
        page[0] = '\0';
    send_text(s, 200, "OK", page);
    free(page);
}

static void send_file(int s, const char *full, bool head_only)
{
    int f = file_open(full, FILE_READ);
    struct file_info st;
    if (f < 0 || file_fstat(f, &st) < 0) {
        if (f >= 0)
            handle_close(f);
        send_text(s, f == -EACCES ? 403 : 404, f == -EACCES ? "Forbidden" : "Not Found",
                  f == -EACCES ? "not allowed\n" : "no such file\n");
        return;
    }
    char head[256];
    size_t n = snprintf(head, sizeof head,
                        "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lu\r\n"
                        "Connection: close\r\nServer: LearnOS-httpd\r\n\r\n",
                        content_type(full), (unsigned long)st.size);
    long err = socket_send_all(s, head, n);
    uint8_t *chunk = head_only ? NULL : malloc(CHUNK);
    while (err >= 0 && chunk != NULL) {
        long got = file_read(f, chunk, CHUNK);
        if (got <= 0)
            break;
        err = socket_send_all(s, chunk, (size_t)got);
    }
    free(chunk);
    handle_close(f);
}

static void serve(int s, const struct socket_address *peer)
{
    char head[REQUEST_MAX];
    struct request r;
    char who[24];
    socket_format_address(peer, who);
    socket_setopt(s, SOCKET_OPT_SEND_TIMEOUT, SEND_TIMEOUT_MS);
    if (!read_request(s, head, sizeof head)) {
        printf("httpd: %s: no complete request in time\n", who);
        return;
    }
    if (!parse_request(head, &r)) {
        send_text(s, 400, "Bad Request", "bad request\n");
        printf("httpd: %s: bad request\n", who);
        return;
    }
    bool head_only = strcmp(r.method, "HEAD") == 0;
    if (!head_only && strcmp(r.method, "GET") != 0) {
        send_text(s, 405, "Method Not Allowed", "only GET and HEAD\n");
        return;
    }
    char full[FILE_PATH_MAX * 2];
    snprintf(full, sizeof full, "%s%s", folder, r.path);
    struct file_info st;
    if (file_stat(full, &st) == 0 && st.type == FILE_TYPE_DIR)
        send_listing(s, full, r.path, head_only);
    else
        send_file(s, full, head_only);
    printf("httpd: %s %s %s\n", who, r.method, r.path);
}

/* Close gently: say we're done, then let the client close first (up to
 * 2 s). Closing with its bytes unread would reset the connection and
 * could cut off the end of the answer it hasn't received yet. */
static void finish(int s)
{
    socket_shutdown(s, SOCKET_SHUT_WRITE);
    socket_setopt(s, SOCKET_OPT_RECV_TIMEOUT, 2000);
    char junk[512];
    for (int i = 0; i < 128 && socket_recv(s, junk, sizeof junk) > 0; i++)
        ;
    handle_close(s);
}

int main(int argc, char **argv)
{
    int64_t port = 8080, limit = -1;
    int positional = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc && parse_int(argv[i + 1], &limit)) {
            i++;
        } else if (positional == 0 && parse_int(argv[i], &port) && port >= 1 && port <= 65535) {
            positional++;
        } else if (positional == 1 && argv[i][0] != '-') {
            folder = argv[i];
            positional++;
        } else {
            printf("usage: httpd [-n COUNT] [PORT [FOLDER]]   e.g. httpd 8080 /home/root\n");
            return 2;
        }
    }
    int l = tcp_listen((uint16_t)port, 16);
    if (l < 0) {
        printf("httpd: can't listen on port %ld: %s%s\n", (long)port, error_name(-l),
               l == -EACCES ? " (ports below 1024 are root's)" : "");
        return 1;
    }
    printf("httpd: serving %s on port %ld (plain HTTP)\n", folder, (long)port);
    socket_firewall_warning(l, "httpd");     /* "the firewall blocks port ...": say how to allow it */
    for (int64_t served = 0; limit < 0 || served < limit; served++) {
        struct socket_address peer;
        int s = socket_accept(l, &peer);
        if (s < 0) {
            printf("httpd: %s\n", error_name(-s));
            break;
        }
        serve(s, &peer);
        finish(s);
    }
    handle_close(l);
    return 0;
}

/*
 * e2e_test.c - the network tools against real servers on the HOST.
 *
 * tests/run-tests.sh starts tests/net-host.py next to QEMU. The helper
 * runs an HTTP server and a small DNS server on the host, and forwards
 * two host ports into this machine (QEMU "hostfwd"): one to our port
 * 5555, for this conversation, and one to 8080. Then:
 *
 *   1. the helper connects to us (a guest TCP server reached from the
 *      host) and we tell it we're ready;
 *   2. it tells us its ports and the SHA-256 of the file it serves;
 *   3. as an ordinary user we run `fetch` for that file from the host
 *      (10.0.2.2 is the host as seen from inside QEMU), and again through
 *      a redirect to a chunked copy, each checked by SHA-256 - and report
 *      the speed;
 *   4. we run `nslookup` against the helper's DNS server: a name, a
 *      CNAME chain, a name whose answer only fits TCP, a missing name;
 *   5. we start `httpd`; the helper downloads the file from us through
 *      the second forwarded port and checks its SHA-256 and speed.
 *
 * The DNS server is the helper's, not QEMU's (10.0.2.3, which forwards
 * to the host's resolver): the test must not depend on the internet.
 * Without the helper (no connection within 45 s) the test says
 * "skipped"; run-tests.sh fails on its own if the helper didn't finish.
 */
#include "test/ktest.h"
#include "net/netk_ktest.h"
#include "net/inet.h"
#include "net/net.h"
#include "net/firewall.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define CONTROL_PORT    5555
#define HTTPD_PORT      "8080"
#define WAIT_FOR_HOST   45000

static struct netdev *online_adapter(void)
{
    for (size_t i = 0; i < netdev_count(); i++) {
        struct netdev *dev = netdev_at(i);
        if (dev->ip.address != 0)
            return dev;
    }
    return NULL;
}

/* A line from the helper (without the newline), waiting up to `ms`. */
static bool read_line(struct sock *s, char *out, size_t size, uint64_t ms)
{
    size_t n = 0;
    uint64_t end = timer_uptime_ms() + ms;
    while (timer_uptime_ms() < end) {
        char c;
        long got = sock_recv(s, &c, 1);
        if (got == -EAGAIN) {
            thread_sleep_ms(5);
            continue;
        }
        if (got <= 0)
            return false;
        if (c == '\n') {
            out[n] = '\0';
            return true;
        }
        if (n + 1 >= size)
            return false;
        out[n++] = c;
    }
    return false;
}

static void say(struct sock *s, const char *text)
{
    sock_setopt(s, SOCKET_OPT_NONBLOCK, 0);
    sock_send(s, text, strlen(text));
    sock_setopt(s, SOCKET_OPT_NONBLOCK, 1);
}

/* Run a program as an ordinary user; its exit code, and how long it took. */
static int run(const char **argv, size_t argc, uint64_t *ms)
{
    struct cred user = CRED_USER;
    struct process *p;
    uint64_t start = timer_uptime_ms();
    if (process_spawn_as(argv[0], argv, argc, NULL, "/", 0, &user, &p) < 0)
        return -1;
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    if (ms)
        *ms = timer_uptime_ms() - start;
    return code;
}

/* "HTTP 34567 3145728 <sha256> DNS 34568" */
struct plan {
    char http_port[8], size[16], sha[72], dns_port[8];
};

static bool parse_plan(const char *line, struct plan *p)
{
    char words[6][72];
    int count = 0;
    while (*line && count < 6) {
        while (*line == ' ')
            line++;
        size_t n = 0;
        while (*line && *line != ' ' && n + 1 < sizeof words[0])
            words[count][n++] = *line++;
        words[count][n] = '\0';
        if (n > 0)
            count++;
    }
    if (count != 6 || strcmp(words[0], "HTTP") != 0 || strcmp(words[4], "DNS") != 0 ||
        strlen(words[3]) != 64)
        return false;
    strlcpy(p->http_port, words[1], sizeof p->http_port);
    strlcpy(p->size, words[2], sizeof p->size);
    strlcpy(p->sha, words[3], sizeof p->sha);
    strlcpy(p->dns_port, words[5], sizeof p->dns_port);
    return true;
}

static uint64_t parse_decimal(const char *text)
{
    uint64_t v = 0;
    while (*text >= '0' && *text <= '9')
        v = v * 10 + (uint64_t)(*text++ - '0');
    return v;
}

static void report_speed(const char *what, uint64_t bytes, uint64_t ms)
{
    uint64_t rate = ms ? bytes * 1000 / ms : 0;     /* bytes per second */
    kprintf("\n      %s: %lu KB in %lu ms = %lu.%02lu MB/s\n", what, bytes / 1024, ms,
            rate / 1000000, rate % 1000000 / 10000);
}

/* Steps 3 and 4. */
static void guest_side(struct ktest_context *ktest_ctx, struct sock *control,
                       const struct plan *plan)
{
    char url[96], line[160];
    uint64_t ms, bytes = parse_decimal(plan->size);
    ksnprintf(url, sizeof url, "http://10.0.2.2:%s/blob.bin", plan->http_port);
    const char *fetch[] = { "fetch", "-q", "--sha256", plan->sha, url, "/tmp/e2e.bin" };
    KCHECK_EQ(run(fetch, 6, &ms), 0);
    report_speed("fetch from the host", bytes, ms);
    ksnprintf(line, sizeof line, "FETCH %lu %lu\n", bytes, ms);
    say(control, line);
    ksnprintf(url, sizeof url, "http://10.0.2.2:%s/redirect-chunked", plan->http_port);
    const char *chunked[] = { "fetch", "-q", "--sha256", plan->sha, url, "/tmp/e2e2.bin" };
    KCHECK_EQ(run(chunked, 6, NULL), 0);

    const char *a[] = { "nslookup", "-p", plan->dns_port, "--expect", "192.0.2.77",
                        "e2e.kovalen.test", "10.0.2.2" };
    KCHECK_EQ(run(a, 7, NULL), 0);
    const char *cname[] = { "nslookup", "-p", plan->dns_port, "--expect", "192.0.2.77",
                            "alias.kovalen.test", "10.0.2.2" };
    KCHECK_EQ(run(cname, 7, NULL), 0);
    const char *tcp[] = { "nslookup", "-p", plan->dns_port, "--expect", "192.0.2.78",
                          "big.kovalen.test", "10.0.2.2" };
    KCHECK_EQ(run(tcp, 7, NULL), 0);
    const char *missing[] = { "nslookup", "-p", plan->dns_port, "nosuch.kovalen.test",
                              "10.0.2.2" };
    KCHECK_EQ(run(missing, 5, NULL), 1);
}

/* Step 5: httpd for one request; the helper fetches /e2e.bin from it. */
static void host_side(struct ktest_context *ktest_ctx, struct sock *control)
{
    struct cred user = CRED_USER;
    struct process *httpd;
    const char *argv[] = { "httpd", "-n", "1", HTTPD_PORT, "/tmp" };
    KCHECK_EQ(process_spawn_as("httpd", argv, 5, NULL, "/", 0, &user, &httpd), 0);
    thread_sleep_ms(300);                       /* let it start listening */
    say(control, "HTTPD " HTTPD_PORT " /e2e.bin\n");
    char line[96];
    bool answered = read_line(control, line, sizeof line, 60000);
    if (!answered)
        process_kill(httpd);                    /* (checks after: a failed one returns) */
    int code = -1;
    process_wait(httpd, &code, false, WAIT_FOREVER);
    process_release(httpd);
    KCHECK(answered);
    kprintf("\n      host says: %s", line);
    KCHECK(strncmp(line, "HTTPD-OK", 8) == 0);
    KCHECK_EQ(code, 0);
}

KTEST_WITH_NETK(net_tools_end_to_end_with_the_host)
{
    struct netdev *dev = NULL;
    uint64_t end = timer_uptime_ms() + 15000;
    while ((dev = online_adapter()) == NULL && timer_uptime_ms() < end)
        thread_sleep_ms(20);
    if (dev == NULL) {
        kprintf("(skipped - no network address) ");
        return;
    }
    /* The host is "the network" for the firewall: our two servers need
     * rules (temporary ones, never saved). */
    firewall_allow_temporary(FIREWALL_TCP, CONTROL_PORT, CONTROL_PORT);
    firewall_allow_temporary(FIREWALL_TCP, 8080, 8080);
    struct sock *l, *control = NULL;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &l), 0);
    sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_bind(l, 0, CONTROL_PORT), 0);
    KCHECK_EQ(sock_listen(l, 1), 0);
    end = timer_uptime_ms() + WAIT_FOR_HOST;
    while (sock_accept(l, &control) != 0 && timer_uptime_ms() < end)
        thread_sleep_ms(20);
    sock_close(l);
    if (control == NULL) {
        firewall_remove_temporary(FIREWALL_TCP, CONTROL_PORT, CONTROL_PORT);
        firewall_remove_temporary(FIREWALL_TCP, 8080, 8080);
        kprintf("(skipped - no host helper connected) ");
        return;
    }
    sock_setopt(control, SOCKET_OPT_NONBLOCK, 1);
    say(control, "KOVALEN-E2E READY\n");
    char line[200];
    struct plan plan;
    bool planned = read_line(control, line, sizeof line, 10000) && parse_plan(line, &plan);
    KCHECK(planned);
    if (planned) {
        guest_side(ktest_ctx, control, &plan);
        host_side(ktest_ctx, control);
    }
    say(control, "DONE\n");
    sock_close(control);
    firewall_remove_temporary(FIREWALL_TCP, CONTROL_PORT, CONTROL_PORT);
    firewall_remove_temporary(FIREWALL_TCP, 8080, 8080);
}

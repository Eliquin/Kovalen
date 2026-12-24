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
 *   5. TLS (G7c, docs/TLS.md): the helper names one TLS server per case
 *      ("TLS tls13=PORT expired=PORT ..."); tlstest and Mbed TLS's
 *      self-test run, then `fetch https://` and `tlstest expect` against
 *      each: the good ones must connect and download (SHA-256 checked),
 *      every bad one must be refused for its own reason, a body cut off
 *      without TLS's close must fail, and a redirect from https:// to
 *      http:// must be refused. Then handshake time and MB/s are measured;
 *   6. we start `httpd`; the helper downloads the file from us through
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
#include "net/fwguard.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "fs/vfs.h"
#include "mm/kheap.h"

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
static int run_in(const char *cwd, const char **argv, size_t argc, uint64_t *ms)
{
    struct cred user = CRED_USER;
    struct process *p;
    uint64_t start = timer_uptime_ms();
    if (process_spawn_as(argv[0], argv, argc, NULL, cwd, 0, &user, &p) < 0)
        return -1;
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    if (ms)
        *ms = timer_uptime_ms() - start;
    return code;
}

/* As an ordinary user, in / (where it can't write: FILE must be named). */
static int run(const char **argv, size_t argc, uint64_t *ms)
{
    return run_in("/", argv, argc, ms);
}

/* A small file put there by the test (root's), to see it survive. */
static int put_text(const char *path, const char *text)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, text, strlen(text));
    vfs_close(f);
    return n == (long)strlen(text) ? 0 : -EIO;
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

/* "TLS tls13=40001 expired=40002 ..." - the helper's TLS servers. */
#define TLS_CASES_MAX 16
struct tls_cases {
    size_t count;
    char name[TLS_CASES_MAX][16];
    char port[TLS_CASES_MAX][8];
};

static bool parse_tls(const char *line, struct tls_cases *t)
{
    memset(t, 0, sizeof *t);
    if (strncmp(line, "TLS", 3) != 0 || (line[3] != ' ' && line[3] != '\0'))
        return false;
    line += 3;
    while (*line) {
        while (*line == ' ')
            line++;
        if (*line == '\0')
            break;
        if (t->count == TLS_CASES_MAX)
            return false;
        size_t n = 0;
        while (*line && *line != '=' && *line != ' ' && n + 1 < sizeof t->name[0])
            t->name[t->count][n++] = *line++;
        if (*line++ != '=' || n == 0)
            return false;
        n = 0;
        while (*line >= '0' && *line <= '9' && n + 1 < sizeof t->port[0])
            t->port[t->count][n++] = *line++;
        if (n == 0 || (*line != ' ' && *line != '\0'))
            return false;
        t->count++;
    }
    return true;
}

static const char *tls_port(const struct tls_cases *t, const char *name)
{
    for (size_t i = 0; i < t->count; i++)
        if (strcmp(t->name[i], name) == 0)
            return t->port[i];
    return NULL;
}

/* tlstest expect 10.0.2.2 PORT RESULT for the case `name`. Cases this
 * host couldn't serve (an OpenSSL without TLS 1.1, say) are left out by
 * the helper and said so in its log; the good ones are required. */
static void tls_expect(struct ktest_context *ktest_ctx, const struct tls_cases *t,
                       const char *name, const char *result, bool required)
{
    const char *port = tls_port(t, name);
    if (port == NULL) {
        kprintf("\n      TLS case %s: not served by this host%s", name,
                required ? " - REQUIRED" : " (left out)");
        KCHECK(!required);
        return;
    }
    const char *argv[] = { "tlstest", "expect", "10.0.2.2", port, result };
    int code = run(argv, 5, NULL);
    if (code != 0)
        kprintf("\n      TLS case %s: expected '%s', tlstest says %d", name, result, code);
    KCHECK_EQ(code, 0);
}

/* Step 5. */
static void tls_side(struct ktest_context *ktest_ctx, struct sock *control,
                     const struct plan *plan, const struct tls_cases *t)
{
    const char *unit[] = { "tlstest", "unit" };
    KCHECK_EQ(run(unit, 2, NULL), 0);
    const char *selftest[] = { "tlsselftest" };
    KCHECK_EQ(run(selftest, 1, NULL), 0);

    /* What must work: three ways in, and a whole download over TLS 1.3. */
    tls_expect(ktest_ctx, t, "tls13", "ok", true);
    tls_expect(ktest_ctx, t, "tls12-ec", "ok", true);
    tls_expect(ktest_ctx, t, "tls12-chacha", "ok", true);
    const char *good = tls_port(t, "tls13");
    if (good != NULL) {
        char url[96], line[96];
        uint64_t ms, bytes = parse_decimal(plan->size);
        ksnprintf(url, sizeof url, "https://10.0.2.2:%s/blob.bin", good);
        const char *fetch[] = { "fetch", "-q", "--sha256", plan->sha, url, "/tmp/tls.bin" };
        KCHECK_EQ(run(fetch, 6, &ms), 0);
        report_speed("fetch https:// from the host (TLS 1.3)", bytes, ms);
        ksnprintf(line, sizeof line, "TLSFETCH %lu bytes in %lu ms\n", bytes, ms);
        say(control, line);
        /* No length: TLS's close ends the body; a cut connection fails
         * and leaves no file behind. */
        ksnprintf(url, sizeof url, "https://10.0.2.2:%s/until-close-proper", good);
        const char *proper[] = { "fetch", "-q", url, "/tmp/tls-proper.bin" };
        KCHECK_EQ(run(proper, 4, NULL), 0);
        struct file_info st;
        KCHECK_EQ(vfs_stat("/tmp/tls-proper.bin", &st), 0);
        KCHECK_EQ(st.size, 100000u);
        /* K480: the download goes to FILE.part; a cut one is deleted and
         * the FILE already there is left as it was. */
        ksnprintf(url, sizeof url, "https://10.0.2.2:%s/until-close-cut", good);
        KCHECK_EQ(put_text("/tmp/tls-cut.bin", "kept"), 0);
        const char *cut[] = { "fetch", "-q", url, "/tmp/tls-cut.bin" };
        KCHECK_EQ(run(cut, 4, NULL), 1);
        KCHECK_EQ(vfs_stat("/tmp/tls-cut.bin", &st), 0);
        KCHECK_EQ(st.size, 4u);
        KCHECK(vfs_stat("/tmp/tls-cut.bin.part", &st) < 0);
        KCHECK(vfs_stat("/tmp/tls-proper.bin.part", &st) < 0);
        /* Never from https:// down to http://. */
        ksnprintf(url, sizeof url, "https://10.0.2.2:%s/to-http", good);
        const char *down[] = { "fetch", "-q", url, "/tmp/tls-down.bin" };
        KCHECK_EQ(run(down, 4, NULL), 1);
        /* fetch's own code for a refused certificate. */
        const char *bad = tls_port(t, "untrusted");
        if (bad != NULL) {
            ksnprintf(url, sizeof url, "https://10.0.2.2:%s/small", bad);
            const char *refused[] = { "fetch", "-q", url, "/tmp/tls-bad.bin" };
            KCHECK_EQ(run(refused, 4, NULL), 6);
        }
    }

    /* What must be refused, each for its own reason. */
    tls_expect(ktest_ctx, t, "wrong-name", "name", true);
    tls_expect(ktest_ctx, t, "expired", "expired", true);
    tls_expect(ktest_ctx, t, "not-yet", "not-yet", true);
    tls_expect(ktest_ctx, t, "self-signed", "untrusted", true);
    tls_expect(ktest_ctx, t, "untrusted", "untrusted", true);
    tls_expect(ktest_ctx, t, "sha1", "certificate", true);
    tls_expect(ktest_ctx, t, "no-chain", "untrusted", true);
    /* An OpenSSL server limited to TLS 1.1 answers our ClientHello with a
     * protocol_version alert (seen on the host with our configuration). */
    tls_expect(ktest_ctx, t, "tls11", "alert", false);
    tls_expect(ktest_ctx, t, "cbc-only", "alert", true);
    /* Not TLS at all: the plain HTTP server. */
    const char *plain[] = { "tlstest", "expect", "10.0.2.2", plan->http_port, "handshake" };
    KCHECK_EQ(run(plain, 5, NULL), 0);

    /* The cost: 10 full handshakes each way, and MB/s (docs/TLS.md). */
    const char *benches[][2] = { { "tls13", "TLS 1.3, RSA-2048 chain, X25519" },
                                 { "tls12-ec", "TLS 1.2, ECDSA P-256" } };
    for (size_t i = 0; i < 2; i++) {
        const char *port = tls_port(t, benches[i][0]);
        if (port == NULL)
            continue;
        const char *bench[] = { "tlstest", "bench", "10.0.2.2", port, "10", "/blob.bin" };
        kprintf("\n      TLS bench (%s):", benches[i][1]);
        KCHECK_EQ(run(bench, 6, NULL), 0);
    }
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
    /* K480: without FILE, the name is the typed address's, not the one a
     * redirect led to; nothing is left as .part. */
    const char *named[] = { "fetch", "-q", "--sha256", plan->sha, url };
    KCHECK_EQ(run_in("/tmp", named, 5, NULL), 0);
    struct file_info st;
    KCHECK_EQ(vfs_stat("/tmp/redirect-chunked", &st), 0);
    KCHECK_EQ(st.size, bytes);
    KCHECK(vfs_stat("/tmp/chunked.bin", &st) < 0);
    KCHECK(vfs_stat("/tmp/redirect-chunked.part", &st) < 0);
    /* A wrong SHA-256 saves nothing (exit 5). */
    const char *wrong[] = { "fetch", "-q", "--sha256",
                            "0000000000000000000000000000000000000000000000000000000000000000",
                            url, "/tmp/e2e-wrong.bin" };
    KCHECK_EQ(run(wrong, 6, NULL), 5);
    KCHECK(vfs_stat("/tmp/e2e-wrong.bin", &st) < 0);
    KCHECK(vfs_stat("/tmp/e2e-wrong.bin.part", &st) < 0);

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

/* Step 6: httpd for one request; the helper fetches /e2e.bin from it. */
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

/* One of our two servers' firewall rules: allow-in for TCP `port` on any
 * network, never saved. Its id (> 0), or 0 when it couldn't be added -
 * then there is nothing of ours to remove (K403: only what this run
 * added is removed, never a rule of the same shape someone else made). */
static uint32_t allow_for_the_test(uint16_t port)
{
    struct net_fw_rule v1 = { .protocol = FIREWALL_TCP, .port_first = port, .port_last = port };
    struct net_fw_rule2 r;
    net_fw_rule2_from_v1(&v1, &r);
    r.profiles = NET_FW_PROFILE_ALL;
    int64_t id = firewall_rule_add(&r, false);
    if (id <= 0)
        kprintf("\n      firewall rule for TCP %u not added: %ld", port, (long)id);
    return id > 0 ? (uint32_t)id : 0;
}

/* What the conversation holds, so the test's body can always give it back
 * - a failed KCHECK returns from the function it is in (K403). */
struct e2e_run {
    struct sock *listener, *control;
    struct tls_cases *tls;
    bool skipped;
};

static void talk_with_the_host(struct ktest_context *ktest_ctx, struct e2e_run *run)
{
    KCHECK_EQ(sock_create(SOCKET_STREAM, &run->listener), 0);
    sock_setopt(run->listener, SOCKET_OPT_NONBLOCK, 1);
    /* As every server does (user/lib/sockets.c tcp_listen): the previous
     * round's control connection may still be in TIME_WAIT on this port,
     * which must not stop a second round in the same boot (K403). */
    KCHECK_EQ(sock_setopt(run->listener, SOCKET_OPT_REUSEADDR, 1), 0);
    KCHECK_EQ(sock_bind(run->listener, 0, CONTROL_PORT), 0);
    KCHECK_EQ(sock_listen(run->listener, 1), 0);
    uint64_t end = timer_uptime_ms() + WAIT_FOR_HOST;
    char line[200];
    struct plan plan;
    bool accepted = false, planned = false;
    /* The host helper keeps connecting until our READY comes (net-host.py
     * connect_to_guest). QEMU's user network may still hand our listener
     * one of its earlier tries that the helper has already given up on:
     * accepted, then closed at once - seen as the first round's only
     * failure in one REPEAT=2 run. Such a connection is let go and the
     * next one taken; one that stays open without a plan still fails. */
    while (!planned && timer_uptime_ms() < end) {
        if (sock_accept(run->listener, &run->control) != 0) {
            thread_sleep_ms(20);
            continue;
        }
        accepted = true;
        sock_setopt(run->control, SOCKET_OPT_NONBLOCK, 1);
        say(run->control, "KOVALEN-E2E READY\n");
        planned = read_line(run->control, line, sizeof line, 10000) && parse_plan(line, &plan);
        if (!planned) {
            kprintf("\n      a control connection gave no plan; waiting for the next");
            sock_close(run->control);
            run->control = NULL;
        }
    }
    sock_close(run->listener);
    run->listener = NULL;
    if (!accepted) {
        run->skipped = true;
        return;
    }
    KCHECK(planned);
    run->tls = kmalloc(sizeof *run->tls);
    KCHECK(run->tls != NULL);
    KCHECK(read_line(run->control, line, sizeof line, 10000) && parse_tls(line, run->tls));
    if (run->tls->count == 0)
        kprintf("\n      the helper serves no TLS (no certificates?) - REQUIRED");
    KCHECK(run->tls->count > 0);
    guest_side(ktest_ctx, run->control, &plan);
    tls_side(ktest_ctx, run->control, &plan, run->tls);
    host_side(ktest_ctx, run->control);
}

/* The files the programs above download into /tmp, and those they must
 * never leave there (a refused or cut download). /tmp is RAM: left there
 * they held 12 MiB for the rest of the run (K654). */
static const char *const downloads[] = {
    "/tmp/e2e.bin", "/tmp/e2e2.bin", "/tmp/redirect-chunked", "/tmp/e2e-wrong.bin",
    "/tmp/tls.bin", "/tmp/tls-proper.bin", "/tmp/tls-cut.bin", "/tmp/tls-down.bin",
    "/tmp/tls-bad.bin",
};

/* Delete them all; false (and said) if one can't be. */
static bool delete_downloads(void)
{
    bool ok = true;
    for (size_t i = 0; i < sizeof downloads / sizeof downloads[0]; i++) {
        int err = vfs_unlink(downloads[i]);
        if (err < 0 && err != -ENOENT) {
            kprintf("\n      %s not deleted: %d", downloads[i], err);
            ok = false;
        }
    }
    return ok;
}

/* Repeatable in one boot (REPEAT=2: tests/net-host.py serves a round
 * after another), and it leaves no firewall rule and no file behind,
 * passed or failed (K403, K654). */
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
    /* No reset of the guard's count of the host between rounds: the
     * host's late segments to connections our programs ended with a reset
     * are stragglers, not probes (K497, fwguard.h), so REPEAT=2 runs as
     * any client talking a lot to one server would. */
    size_t rules_before = firewall_get_rules2(NULL, 0);
    /* The host is "the network" for the firewall: our two servers need
     * rules (temporary ones, never saved). */
    uint32_t control_rule = allow_for_the_test(CONTROL_PORT);
    uint32_t httpd_rule = allow_for_the_test(8080);
    struct e2e_run run = { 0 };
    if (control_rule != 0 && httpd_rule != 0)
        talk_with_the_host(ktest_ctx, &run);
    if (run.listener != NULL)
        sock_close(run.listener);
    if (run.control != NULL) {
        say(run.control, "DONE\n");
        sock_close(run.control);
    }
    kfree(run.tls);
    int control_removed = control_rule ? firewall_rule_remove(control_rule) : 0;
    int httpd_removed = httpd_rule ? firewall_rule_remove(httpd_rule) : 0;
    bool deleted = delete_downloads();
    if (run.skipped)
        kprintf("(skipped - no host helper connected) ");
    KCHECK(control_rule != 0 && httpd_rule != 0);
    KCHECK_EQ(control_removed, 0);
    KCHECK_EQ(httpd_removed, 0);
    KCHECK_EQ(firewall_get_rules2(NULL, 0), rules_before);
    KCHECK(deleted);
    /* K497: a round - and the next one, with REPEAT=2 - never gets the
     * host blocked as a scanner; what the guard let pass as stragglers is
     * shown, for the record. */
    struct net_guard_status gs;
    fwguard_get_status(&gs);
    if (!run.skipped)
        kprintf("(the guard: %lu straggler(s), %lu scan(s)) ", (unsigned long)gs.stragglers,
                (unsigned long)gs.scans);
    KCHECK(!fwguard_blocked(NET_IPV4(10, 0, 2, 2), NULL, NULL));
}

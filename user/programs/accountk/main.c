/*
 * main.c - accountk's loop (accountk.h says what it is).
 *
 * Attach as the account service, read the accounts and tell the kernel
 * who exists, then forever: take the kernel's next request, answer it.
 * One thread; one request at a time - a password check runs to its end
 * before the next one starts.
 */
#include "accountk.h"
#include "sockets.h"                    /* socket_random */
#include "lib/sha256.h"                 /* secure_zero */
#include "init_client.h"

#define WAIT_MS     60000

bool accountk_quiet;

void accountk_log(const char *format, ...)
{
    if (accountk_quiet)
        return;
    char line[200];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    printf("%s\n", line);
}

/* ------------------------------------------------ the kernel, for real -- */

static int64_t k_store_read(void *out, size_t size)
{
    return syscall3(SYS_SECURITY, ACCOUNT_SVC_STORE_READ, out, size);
}

static int k_store_replace(const void *data, size_t size)
{
    return (int)syscall3(SYS_SECURITY, ACCOUNT_SVC_STORE_REPLACE, data, size);
}

static int k_store_set_aside(void)
{
    return (int)syscall1(SYS_SECURITY, ACCOUNT_SVC_STORE_SET_ASIDE);
}

static int k_store_settle(bool whole)
{
    return (int)syscall2(SYS_SECURITY, ACCOUNT_SVC_STORE_SETTLE, whole ? 1 : 0);
}

static int64_t k_store_read_aside(void *out, size_t size)
{
    return syscall3(SYS_SECURITY, ACCOUNT_SVC_STORE_READ_ASIDE, out, size);
}

static void k_pause_ms(uint64_t ms)
{
    sleep_ms(ms);
}

static int k_publish(const struct account_svc_entry *list, size_t count)
{
    return (int)syscall3(SYS_SECURITY, ACCOUNT_SVC_PUBLISH, list, count);
}

static void k_event(uint64_t request, uint32_t type, const char *who, const char *text)
{
    struct account_svc_event e;
    memset(&e, 0, sizeof e);
    e.request_id = request;
    e.type = type;
    strlcpy(e.who, who, sizeof e.who);
    strlcpy(e.text, text, sizeof e.text);
    syscall2(SYS_SECURITY, ACCOUNT_SVC_EVENT, &e);
}

/* Salts and the waits' key: never guessable, so never a fallback. On a
 * computer whose random generator is not ready yet (no processor source
 * Kovalen counts on: the login screen asks the person to move the mouse
 * and type) the kernel says -EAGAIN after a second: ask again, for up to
 * RANDOM_PATIENCE_MS - well within the kernel's 10 s limit for an answer
 * (security/service.c). Longer: -ENOTREADY, and the request is answered
 * "not yet" (K470) - the login screen and the console say so, and the
 * person tries again a moment later; the service keeps running. Bytes
 * already read are wiped. Any other error is the kernel's broken
 * promise: the service stops (initk starts it again). */
#define RANDOM_PATIENCE_MS 4000
static int k_random(void *out, size_t size)
{
    uint8_t *p = out;
    size_t left = size;
    uint64_t give_up = uptime_ms() + RANDOM_PATIENCE_MS;
    while (left > 0) {
        size_t n = left < SOCKET_RANDOM_MAX ? left : SOCKET_RANDOM_MAX;
        int err = socket_random(p, n);
        if (err == -EAGAIN && uptime_ms() < give_up)
            continue;                   /* (each try waits up to a second) */
        if (err == -EAGAIN) {
            secure_zero(out, size);
            printf("the random generator is not ready yet: this request is answered "
                   "\"not yet\"\n");
            return -ENOTREADY;
        }
        if (err < 0) {
            printf("no random bytes from the kernel (%s): stopping\n", error_name(-err));
            exit(1);
        }
        p += n;
        left -= n;
    }
    return 0;
}

static int k_keep(const void *data, size_t size)
{
    return (int)syscall3(SYS_SECURITY, ACCOUNT_SVC_KEEP, data, size);
}

static int64_t k_recall(void *out, size_t size)
{
    return syscall3(SYS_SECURITY, ACCOUNT_SVC_RECALL, out, size);
}

static const struct accountk_io kernel_io = {
    .store_read = k_store_read,
    .store_replace = k_store_replace,
    .store_set_aside = k_store_set_aside,
    .store_settle = k_store_settle,
    .store_read_aside = k_store_read_aside,
    .pause_ms = k_pause_ms,
    .publish = k_publish,
    .event = k_event,
    .random = k_random,
    .now_ms = uptime_ms,
    .keep = k_keep,
    .recall = k_recall,
};
const struct accountk_io *accountk_io = &kernel_io;

/* ---------------------------------------------------------- the loop -- */

static struct account_svc_request request;

static int serve(void)
{
    struct account_svc_boot boot;
    memset(&boot, 0, sizeof boot);
    int err = (int)syscall2(SYS_SECURITY, ACCOUNT_SVC_ATTACH, &boot);
    if (err == -EPERM) {
        printf("accountk: only the account service may run this (initk starts it from "
               "/res/services/accountk.conf)\n");
        return 2;
    }
    if (err < 0) {
        printf("could not attach as the account service (%s)\n", error_name(-err));
        return 3;
    }
    accounts_start(boot.flags);
    /* The directory is published: tell initk (ready = "notify"), so the
     * services that run as a service account can start. Started by the
     * kernel (the tests, the rescue console) there is no initk to tell. */
    if (!(boot.flags & (ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_RESCUE))) {
        struct init_request rq;
        struct init_reply reply;
        memset(&rq, 0, sizeof rq);
        rq.op = INIT_MSG_READY;
        (void)init_client_call(&rq, &reply, 1000);
    }
    printf("attached: passwords are checked here%s%s\n",
           boot.flags & ACCOUNT_SVC_BOOT_RESCUE ? " (for the rescue console)" : "",
           boot.flags & ACCOUNT_SVC_BOOT_TEST ? " (the kernel's tests)" : "");
    for (;;) {
        int64_t r = syscall3(SYS_SECURITY, ACCOUNT_SVC_WAIT, &request, WAIT_MS);
        if (r == 0) {
            struct account_svc_answer answer;
            memset(&answer, 0, sizeof answer);
            answer.id = request.id;
            accounts_handle(&request, &answer);
            secure_zero(&request, sizeof request);
            syscall2(SYS_SECURITY, ACCOUNT_SVC_ANSWER, &answer);
        } else if (r == -EPERM) {
            printf("no longer the account service: stopping\n");
            return 3;
        } else if (r != -ETIMEDOUT && r != -EINTR) {
            printf("waiting for the kernel failed (%s)\n", error_name((int)-r));
            sleep_ms(100);
        }
    }
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return accountk_selftest();
    if (argc != 1) {
        printf("usage: accountk            the account service (initk starts it)\n"
               "       accountk --selftest the file, the passwords and the waits\n");
        return 2;
    }
    return serve();
}

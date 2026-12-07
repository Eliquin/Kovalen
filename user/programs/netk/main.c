/*
 * main.c - netk's loop (netk.h says what it is).
 *
 * Attach as the network service, then forever: wait for the kernel's
 * next event - an adapter's state, a handshake begun or ended, a DHCP
 * message, an EAPOL frame - or for DHCP's next timer, and act on it.
 * One thread; nothing here blocks except the wait.
 */
#include "netk.h"
#include "lib/sha256.h"                 /* secure_zero */

#define WAIT_MAX_MS     60000           /* look at the timers at least this often */
#define BUSY_TRIES      50              /* the station's queue full: try again  */

bool netk_quiet;

void netk_log(const char *format, ...)
{
    if (netk_quiet)
        return;
    char line[200];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    printf("%s\n", line);
}

/* ------------------------------------------------ the kernel, for real -- */

static int k_dhcp_send(uint32_t adapter, const void *message, size_t size, uint32_t from)
{
    return (int)syscall5(SYS_NET, NET_SVC_DHCP_SEND, adapter, (uint64_t)(uintptr_t)message,
                         size, from);
}

static int k_address(const struct net_svc_address *a)
{
    return (int)syscall2(SYS_NET, NET_SVC_ADDRESS, a);
}

/* The station takes our commands into a short queue its thread empties
 * within milliseconds: full only for a moment. */
static int retry_busy(int64_t (*call)(const void *), const void *arg)
{
    int64_t r = -EAGAIN;
    for (int i = 0; i < BUSY_TRIES && r == -EAGAIN; i++) {
        r = call(arg);
        if (r == -EAGAIN)
            sleep_ms(2);
    }
    return (int)r;
}

static struct { uint32_t handshake; const void *frame; size_t size; } eapol_args;
static int64_t eapol_call(const void *unused)
{
    (void)unused;
    return syscall4(SYS_NET, NET_SVC_EAPOL_SEND, eapol_args.handshake,
                    (uint64_t)(uintptr_t)eapol_args.frame, eapol_args.size);
}

static int k_eapol_send(uint32_t handshake, const void *frame, size_t size)
{
    eapol_args.handshake = handshake;
    eapol_args.frame = frame;
    eapol_args.size = size;
    return retry_busy(eapol_call, NULL);
}

static int64_t keys_call(const void *keys)
{
    return syscall2(SYS_NET, NET_SVC_KEYS, keys);
}

static int k_keys(const struct net_svc_keys *keys)
{
    return retry_busy(keys_call, keys);
}

static struct { uint32_t handshake, reason; const char *message; } failed_args;
static int64_t failed_call(const void *unused)
{
    (void)unused;
    return syscall4(SYS_NET, NET_SVC_HANDSHAKE_FAILED, failed_args.handshake,
                    failed_args.reason, (uint64_t)(uintptr_t)failed_args.message);
}

static int k_failed(uint32_t handshake, uint32_t reason, const char *message)
{
    failed_args.handshake = handshake;
    failed_args.reason = reason;
    failed_args.message = message;
    return retry_busy(failed_call, NULL);
}

/* Unpredictable bytes from the kernel (DHCP transaction ids, SNonces). A
 * handshake with a guessable nonce is worse than none: never fall back. */
static void k_random(void *out, size_t size)
{
    uint8_t *p = out;
    while (size > 0) {
        size_t n = size < SOCKET_RANDOM_MAX ? size : SOCKET_RANDOM_MAX;
        int err = socket_random(p, n);
        if (err < 0) {
            printf("no random bytes from the kernel (%s): stopping\n", error_name(-err));
            exit(1);
        }
        p += n;
        size -= n;
    }
}

static const struct netk_io kernel_io = {
    .dhcp_send = k_dhcp_send,
    .address = k_address,
    .eapol_send = k_eapol_send,
    .keys = k_keys,
    .failed = k_failed,
    .random = k_random,
};
const struct netk_io *netk_io = &kernel_io;

/* ---------------------------------------------------------- the loop -- */

static struct net_svc_event event;

static void handle(const struct net_svc_event *e, uint64_t now)
{
    if (e->dropped > 0)
        netk_log("%lu frame(s) were lost before this one (the queue was full)",
                 (unsigned long)e->dropped);
    switch (e->type) {
    case NET_SVC_EVENT_ADAPTER:
        dhcp_adapter(e->adapter, &e->u.adapter_state, now);
        break;
    case NET_SVC_EVENT_HANDSHAKE:
        wpa_handshake(e->handshake, &e->u.handshake_state);
        break;
    case NET_SVC_EVENT_DHCP:
        if (e->length <= sizeof e->u.frame)
            dhcp_receive(e->adapter, e->u.frame, e->length, now);
        break;
    case NET_SVC_EVENT_EAPOL:
        if (e->length <= sizeof e->u.frame)
            wpa_receive(e->handshake, e->u.frame, e->length);
        break;
    default:
        break;
    }
}

static int serve(void)
{
    int err = (int)syscall1(SYS_NET, NET_SVC_ATTACH);
    if (err == -EPERM) {
        printf("netk: only the network service may run this (initk starts it from "
               "/res/services/netk.conf)\n");
        return 2;
    }
    if (err < 0) {
        printf("could not attach as the network service (%s)\n", error_name(-err));
        return 3;
    }
    printf("attached: DHCP and the Wi-Fi key handshakes are done here\n");
    for (;;) {
        uint64_t now = uptime_ms();
        uint64_t next = dhcp_tick(now);
        uint64_t timeout = next == UINT64_MAX ? WAIT_MAX_MS : (next > now ? next - now : 0);
        if (timeout > WAIT_MAX_MS)
            timeout = WAIT_MAX_MS;
        int64_t r = syscall3(SYS_NET, NET_SVC_WAIT, &event, timeout);
        if (r == 1) {
            handle(&event, uptime_ms());
            secure_zero(&event, sizeof event);
        } else if (r == -EPERM) {
            printf("no longer the network service: stopping\n");
            return 3;
        } else if (r < 0 && r != -EINTR) {
            printf("waiting for the kernel failed (%s)\n", error_name((int)-r));
            sleep_ms(100);
        }
    }
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return netk_selftest();
    if (argc != 1) {
        printf("usage: netk            the network service (initk starts it)\n"
               "       netk --selftest DHCP and the handshake against forged answers\n");
        return 2;
    }
    return serve();
}

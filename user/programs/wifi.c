/*
 * wifi - Wi-Fi from the shell.
 *
 *   wifi                    what the Wi-Fi adapter is doing (= wifi status)
 *   wifi scan               look for networks (a few seconds) and list them
 *   wifi list               the networks heard recently, strongest first
 *   wifi connect NAME       connect; asks for the password (not shown as
 *                           it is typed) when the network needs one
 *   wifi connect NAME PASSWORD   the same, password given (then it is in
 *                           the shell history and the program's
 *                           arguments: prefer being asked; run as root,
 *                           the security log leaves it out - kernel
 *                           security_argument_is_secret, review r3)
 *        --once             ... and don't save it (no auto-connect at boot)
 *   wifi disconnect         leave the network (stays off until connect)
 *   wifi known              the saved networks
 *   wifi forget NAME        delete a saved network
 *   wifi auto NAME on|off   join a saved network by itself, or only when
 *                           asked to
 *   wifi priority NAME N    0-15 (8 normal): of the saved networks in
 *                           range the highest is joined by itself
 *   wifi on | off           switch the radio on or off (kept: off stays
 *                           off from one start to the next)
 *   wifi powersave on|off   let the radio doze between the AP's beacons
 *                           while connected (on: the default), or keep it
 *                           awake; kept from one start to the next. The
 *                           boot option wifips=off keeps it off for a boot
 *   wifi log                the driver's detailed log
 *   wifi log save FILE      write it, followed by the kernel log, to FILE
 *                           (e.g. /usb/wifi-log.txt - mount the stick with
 *                           `usbdisk=rw` to write to it) to send it back
 *
 * Connecting, disconnecting, forgetting and on/off are for root and the
 * person logged in at the screen; anyone may look. Everything goes
 * through SYS_NET's Wi-Fi operations (abi/net.h). The password is handed
 * to the kernel, which turns it into the key and forgets it; this
 * program wipes its copy straight after.
 */
#include "kovalen.h"

static const char *security_name(uint32_t s)
{
    static const char *const names[] = { "open", "WPA2", "WPA3", "Enterprise", "WEP",
                                         "WPA (TKIP)", "other" };
    return s < sizeof names / sizeof names[0] ? names[s] : "other";
}

static const char *state_name(uint32_t s)
{
    static const char *const names[] = { "no Wi-Fi adapter", "unavailable", "starting",
                                         "off", "not connected", "connecting",
                                         "checking the password", "connected" };
    return s < sizeof names / sizeof names[0] ? names[s] : "?";
}

static const char *bars(int dbm)
{
    if (dbm >= -55) return "[####]";
    if (dbm >= -65) return "[### ]";
    if (dbm >= -75) return "[##  ]";
    if (dbm >= -85) return "[#   ]";
    return "[    ]";
}

static const char *error_text(int err)
{
    switch (err) {
    case -EPERM:     return "only root or the person logged in may do that";
    case -ENODEV:    return "no usable Wi-Fi adapter";
    case -ENOENT:    return "no such network (saved or heard)";
    case -EBUSY:     return "busy (connecting); try again in a moment";
    case -EINVAL:    return "invalid name or password (8-63 characters, or 64 hex digits)";
    case -ENETDOWN:  return "Wi-Fi is switched off (wifi on)";
    default:         return error_name(err);
    }
}

static int show_status(void)
{
    struct net_wifi_status s;
    int err = wifi_status(&s);
    if (err < 0) {
        printf("wifi: %s\n", error_text(err));
        return 1;
    }
    if (s.state == NET_WIFI_NO_DEVICE) {
        printf("No Wi-Fi adapter Kovalen can use.\n");
        return 0;
    }
    printf("%s: %s\n", s.device, state_name(s.state));
    if (s.state >= NET_WIFI_CONNECTING && (s.flags & NET_WIFI_FLAG_NAMES_HIDDEN)) {
        /* K1064: the kernel tells names and access points only to root
         * and the person logged in. */
        printf("  network  (not shown: only root and the person logged in see Wi-Fi names)\n");
    } else if (s.state >= NET_WIFI_CONNECTING) {
        printf("  network  %s (%s), channel %u\n", s.ssid, security_name(s.security), s.channel);
        printf("  AP       %02x:%02x:%02x:%02x:%02x:%02x  signal %d dBm %s\n", s.bssid[0],
               s.bssid[1], s.bssid[2], s.bssid[3], s.bssid[4], s.bssid[5], s.signal_dbm,
               bars(s.signal_dbm));
        if (s.state == NET_WIFI_CONNECTED)
            printf("  address  %s\n", (s.flags & NET_WIFI_FLAG_ONLINE) ? "yes (DHCP)"
                                                                      : "waiting for DHCP");
    }
    if (s.flags & NET_WIFI_FLAG_SCANNING)
        printf("  scanning...\n");
    if (s.message[0])
        printf("  %s%s\n", (s.flags & NET_WIFI_FLAG_FAILED) ? "last attempt: " : "",
               s.message);
    if (s.flags & NET_WIFI_FLAG_FIRMWARE_MISSING)
        printf("  The firmware file is not on the boot medium: run tools/fetch_firmware.sh\n"
               "  on the build machine and rebuild the ISO.\n");
    if (s.flags & NET_WIFI_FLAG_POWER_SAVE_OFF)
        printf("  power saving off (wifi powersave on; the boot option wifips=off keeps it off)\n");
    else if (s.state == NET_WIFI_CONNECTED)
        printf("  power saving %s\n", (s.flags & NET_WIFI_FLAG_POWER_SAVE)
                                         ? "on (the radio dozes between beacons)"
                                         : "not in use (the adapter stays awake)");
    printf("  %u network%s in the list (wifi list)\n", s.results, s.results == 1 ? "" : "s");
    return 0;
}

static int show_list(void)
{
    static struct net_wifi_bss list[NET_WIFI_RESULTS_MAX];
    int n = wifi_results(list, NET_WIFI_RESULTS_MAX);
    if (n < 0) {
        printf("wifi: %s\n", error_text(n));
        return 1;
    }
    if (n == 0) {
        printf("No networks heard (wifi scan).\n");
        return 0;
    }
    printf("  %-32s  %-6s %4s  %-10s %s\n", "NETWORK", "SIGNAL", "CH", "SECURITY", "");
    for (int i = 0; i < n && i < NET_WIFI_RESULTS_MAX; i++) {
        const struct net_wifi_bss *b = &list[i];
        printf("%c %-32s  %s %4u  %-10s %s%s\n",
               (b->flags & NET_WIFI_BSS_CURRENT) ? '*' : ' ',
               b->ssid_len ? b->ssid : "(hidden)", bars(b->signal_dbm), b->channel,
               security_name(b->security), (b->flags & NET_WIFI_BSS_SAVED) ? "saved " : "",
               (b->flags & NET_WIFI_BSS_SUPPORTED) ? "" : "(not supported)");
    }
    return 0;
}

static int do_scan(void)
{
    int err = wifi_scan();
    if (err < 0) {
        printf("wifi: %s\n", error_text(err));
        return 1;
    }
    printf("Scanning");
    for (int i = 0; i < 100; i++) {         /* up to 10 s */
        sleep_ms(100);
        struct net_wifi_status s;
        if (wifi_status(&s) == 0 && !(s.flags & NET_WIFI_FLAG_SCANNING) && i >= 5)
            break;
        if (i % 5 == 0)
            putchar('.');
    }
    printf("\n");
    return show_list();
}

/* Read a password without showing it (one '*' per character). */
static long read_secret(char *out, size_t size)
{
    size_t n = 0;
    for (;;) {
        int c = getchar();
        if (c < 0)
            return c;
        if (c == '\n' || c == '\r')
            break;
        if (c == 8 || c == 127) {
            if (n > 0) {
                n--;
                printf("\b \b");
            }
            continue;
        }
        if (c == 3 || c == 27) {            /* Ctrl+C, Esc: give up */
            memset(out, 0, size);
            return -EINTR;
        }
        if (c >= 32 && c < 127 && n + 1 < size) {
            out[n++] = (char)c;
            putchar('*');
        }
    }
    out[n] = '\0';
    printf("\n");
    return (long)n;
}

static bool network_needs_password(const char *ssid, bool *known)
{
    static struct net_wifi_bss list[NET_WIFI_RESULTS_MAX];
    int n = wifi_results(list, NET_WIFI_RESULTS_MAX);
    *known = false;
    for (int i = 0; i < n && i < NET_WIFI_RESULTS_MAX; i++)
        if (strcmp(list[i].ssid, ssid) == 0) {
            *known = true;
            if (list[i].flags & NET_WIFI_BSS_SAVED)
                return false;
            return list[i].security != NET_WIFI_SEC_OPEN;
        }
    return true;
}

static int do_connect(int argc, char **argv)
{
    bool once = false;
    const char *ssid = NULL, *password = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--once") == 0)
            once = true;
        else if (ssid == NULL)
            ssid = argv[i];
        else if (password == NULL)
            password = argv[i];
    }
    if (ssid == NULL || strlen(ssid) == 0 || strlen(ssid) > NET_WIFI_SSID_MAX) {
        printf("usage: wifi connect NAME [PASSWORD] [--once]\n");
        return 2;
    }
    static struct net_wifi_connect request;
    memset(&request, 0, sizeof request);
    memcpy(request.ssid, ssid, strlen(ssid));
    request.ssid_len = (uint32_t)strlen(ssid);
    request.flags = once ? 0 : NET_WIFI_CONNECT_SAVE;
    if (password != NULL) {
        if (strlen(password) >= sizeof request.passphrase) {
            printf("wifi: the password is too long\n");
            return 2;
        }
        memcpy(request.passphrase, password, strlen(password));
    } else {
        bool heard;
        if (network_needs_password(ssid, &heard)) {
            printf("Password for %s%s: ", ssid, heard ? "" : " (if it has one)");
            long n = read_secret(request.passphrase, sizeof request.passphrase);
            if (n < 0) {
                memset(&request, 0, sizeof request);
                printf("\nCancelled.\n");
                return 1;
            }
        }
    }
    int err = wifi_connect(&request);
    memset(&request, 0, sizeof request);      /* the password: gone */
    if (err < 0) {
        printf("wifi: %s\n", error_text(err));
        return 1;
    }
    /* Follow it for up to 30 s. */
    uint32_t last = 0xFFFFFFFFu;
    for (int i = 0; i < 300; i++) {
        struct net_wifi_status s;
        if (wifi_status(&s) < 0)
            break;
        if (s.state != last) {
            printf("  %s%s%s\n", state_name(s.state), s.message[0] ? ": " : "", s.message);
            last = s.state;
        }
        if (s.state == NET_WIFI_CONNECTED && (s.flags & NET_WIFI_FLAG_ONLINE)) {
            printf("Connected to %s, with an address.\n", s.ssid);
            return 0;
        }
        if (s.flags & NET_WIFI_FLAG_FAILED && s.state <= NET_WIFI_DISCONNECTED) {
            printf("Not connected: %s\n", s.message);
            return 1;
        }
        sleep_ms(100);
    }
    printf("Still trying in the background (wifi status).\n");
    return 0;
}

static int do_log(int argc, char **argv)
{
    bool save = argc >= 4 && strcmp(argv[2], "save") == 0;
    size_t size = 64 * 1024 + (save ? NET_WIFI_LOG_KERNEL_MAX : 0) + 1;
    char *text = malloc(size);
    if (text == NULL) {
        printf("wifi: out of memory\n");
        return 1;
    }
    long n = save ? wifi_log_with_kernel(text, size) : wifi_log(text, size);
    if (save && n == -EPERM) {
        /* The kernel log is root's: the Wi-Fi log alone, then. */
        printf("wifi: the kernel log is root's ('sudo wifi log save %s' adds it); "
               "saving the Wi-Fi log only\n", argv[3]);
        n = wifi_log(text, size);
    }
    if (n < 0) {
        printf("wifi: %s\n", error_text((int)n));
        free(text);
        return 1;
    }
    if (!save) {
        console_write(text, (size_t)n);
        free(text);
        return 0;
    }
    const char *path = argv[3];
    int f = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (f < 0) {
        printf("wifi: can't write %s: %s\n", path,
               f == -EROFS ? "read-only (USB disks are written only in a boot that writes to "
                             "USB disks: a boot menu entry)" : error_name(f));
        free(text);
        return 1;
    }
    static const char head[] = "Kovalen Wi-Fi log\n=================\n";
    long w1 = file_write(f, head, sizeof head - 1);
    long w2 = file_write(f, text, (size_t)n);
    handle_close(f);
    free(text);
    if (w1 < 0 || w2 != n) {
        printf("wifi: writing %s failed\n", path);
        return 1;
    }
    printf("Saved %ld bytes to %s.\n", n + (long)sizeof head - 1, path);
    return 0;
}

static int do_known(void)
{
    struct net_wifi_known known[NET_WIFI_KNOWN_MAX];
    int n = wifi_known(known, NET_WIFI_KNOWN_MAX);
    if (n < 0) {
        printf("wifi: %s\n", error_text(n));
        return 1;
    }
    if (n == 0)
        printf("No saved networks.\n");
    for (int i = 0; i < n && i < NET_WIFI_KNOWN_MAX; i++)
        printf("  %s%s  priority %u%s\n", known[i].ssid,
               (known[i].flags & NET_WIFI_KNOWN_OPEN) ? " (open)" : "",
               NET_WIFI_KNOWN_PRIORITY(known[i].flags),
               (known[i].flags & NET_WIFI_KNOWN_NO_AUTO) ? ", joined only when asked" : "");
    return 0;
}

/* `wifi auto NAME on|off`, `wifi priority NAME N`: change one saved network. */
static int do_known_set(const char *what, const char *name, const char *value)
{
    struct net_wifi_known known[NET_WIFI_KNOWN_MAX];
    int n = wifi_known(known, NET_WIFI_KNOWN_MAX);
    for (int i = 0; i < n && i < NET_WIFI_KNOWN_MAX; i++) {
        if (strcmp(known[i].ssid, name) != 0)
            continue;
        struct net_wifi_known k = known[i];
        if (strcmp(what, "auto") == 0) {
            if (strcmp(value, "on") == 0)
                k.flags &= ~NET_WIFI_KNOWN_NO_AUTO;
            else if (strcmp(value, "off") == 0)
                k.flags |= NET_WIFI_KNOWN_NO_AUTO;
            else
                return printf("wifi: say 'on' or 'off'\n"), 2;
        } else {
            int64_t p;
            if (!parse_int(value, &p) || p < 0 || p > (int64_t)NET_WIFI_PRIORITY_MAX)
                return printf("wifi: the priority is a number from 0 to %u\n",
                              NET_WIFI_PRIORITY_MAX), 2;
            k.flags = (k.flags & ~NET_WIFI_KNOWN_PRIORITY_MASK) |
                      ((uint32_t)p << NET_WIFI_KNOWN_PRIORITY_SHIFT);
        }
        int err = wifi_known_set(&k);
        if (err < 0) {
            printf("wifi: %s\n", error_text(err));
            return 1;
        }
        if (strcmp(what, "auto") == 0)
            printf("%s is joined %s now.\n", name,
                   (k.flags & NET_WIFI_KNOWN_NO_AUTO) ? "only when asked" : "by itself");
        else
            printf("%s has priority %u now.\n", name, NET_WIFI_KNOWN_PRIORITY(k.flags));
        return 0;
    }
    printf("wifi: %s is not a saved network ('wifi known' lists them)\n", name);
    return 1;
}

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "status";
    int err;
    if (strcmp(what, "status") == 0)
        return show_status();
    if (strcmp(what, "scan") == 0)
        return do_scan();
    if (strcmp(what, "list") == 0)
        return show_list();
    if (strcmp(what, "connect") == 0)
        return do_connect(argc, argv);
    if (strcmp(what, "known") == 0)
        return do_known();
    if (strcmp(what, "log") == 0)
        return do_log(argc, argv);
    if ((strcmp(what, "auto") == 0 || strcmp(what, "priority") == 0) && argc == 4)
        return do_known_set(what, argv[2], argv[3]);
    if (strcmp(what, "disconnect") == 0) {
        err = wifi_disconnect();
    } else if (strcmp(what, "forget") == 0 && argc > 2) {
        err = wifi_forget(argv[2], strlen(argv[2]));
    } else if (strcmp(what, "on") == 0 || strcmp(what, "off") == 0) {
        err = wifi_enable(strcmp(what, "on") == 0);
    } else if (strcmp(what, "powersave") == 0 && argc == 3 &&
               (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "off") == 0)) {
        err = wifi_power_save(strcmp(argv[2], "on") == 0);
        if (err == -EBUSY) {
            printf("wifi: power saving is off for this boot (the boot option wifips=off)\n");
            return 1;
        }
    } else {
        printf("usage: wifi [status | scan | list | connect NAME [PASSWORD] [--once] |\n"
               "             disconnect | known | forget NAME | auto NAME on|off |\n"
               "             priority NAME 0-15 | on | off | powersave on|off |\n"
               "             log [save FILE]]\n");
        return 2;
    }
    if (err < 0) {
        printf("wifi: %s\n", error_text(err));
        return 1;
    }
    if (strcmp(what, "disconnect") == 0)
        printf("Disconnected from Wi-Fi.\n");
    else if (strcmp(what, "forget") == 0)
        printf("%s is forgotten: it is no longer joined by itself.\n", argv[2]);
    else if (strcmp(what, "powersave") == 0)
        printf("Power saving while connected is %s.\n", argv[2]);
    else
        printf("Wi-Fi is %s.\n", what);
    return 0;
}

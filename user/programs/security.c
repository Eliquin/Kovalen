/*
 * security - execution control and the security log, for people.
 *
 *   security                          what is trusted, and the service
 *   security allow PATH [--removable] root: programs may run from PATH
 *                                     (a folder or one program); a USB
 *                                     stick needs --removable
 *   security disallow PATH            root: not any more
 *   security check PATH               would a program there run?
 *   security log [COUNT]              root: the newest security events
 *   security report TEXT...           add a line to the security log
 *
 * Programs run only from /bin (the boot image) and the places root
 * allowed; the kernel refuses everything else (src/security/policy.c).
 * Run it as root with `sudo security allow /disk/tools`.
 */
#include "kovalen.h"
#include "security.h"
#include "lib/time.h"

static const char *kind_name(uint32_t kind)
{
    switch (kind) {
    case SECURITY_EVENT_LOGIN_OK:         return "login";
    case SECURITY_EVENT_LOGIN_FAILED:     return "login-failed";
    case SECURITY_EVENT_LOGIN_DELAYED:    return "login-delayed";
    case SECURITY_EVENT_PASSWORD_CHANGED: return "password";
    case SECURITY_EVENT_EXEC_REFUSED:     return "exec-refused";
    case SECURITY_EVENT_POLICY_CHANGED:   return "policy";
    case SECURITY_EVENT_STORE_REFUSED:    return "store-refused";
    case SECURITY_EVENT_SERVICE:          return "service";
    case SECURITY_EVENT_RECOVERY:         return "recovery";
    case SECURITY_EVENT_REPORTED:         return "reported";
    case SECURITY_EVENT_ACCOUNT:          return "account";
    case SECURITY_EVENT_NETWORK_REFUSED:  return "network refused";
    case SECURITY_EVENT_NETWORK_BLOCKED:  return "network blocked";
    case SECURITY_EVENT_NETWORK_CAPPED:   return "network cap";
    case SECURITY_EVENT_FIREWALL:         return "firewall";
    case SECURITY_EVENT_FIREWALL_REFUSED: return "firewall refused";
    case SECURITY_EVENT_AGENT:            return "agent";
    default:                              return "event";
    }
}

static int show_status(void)
{
    struct security_status s;
    int err = security_status(&s);
    if (err < 0) {
        printf("security: %s\n", error_name(err));
        return 1;
    }
    if (s.flags & SECURITY_STATUS_SERVICE_RUNNING)
        printf("Security service: running (process %ld, protected)", (long)s.service_pid);
    else if (s.flags & SECURITY_STATUS_SERVICE_FAILED)
        printf("Security service: NOT RUNNING - the kernel does its work");
    else
        printf("Security service: not running yet");
    printf(s.service_restarts ? ", restarted %u time(s)\n" : "\n", s.service_restarts);
    printf("Security store:   %s\n", (s.flags & SECURITY_STATUS_STORE) ? s.store
                                     : "none (no system disk: kept in memory)");
    if (s.flags & SECURITY_STATUS_DEFAULT_ROOT)
        printf("root still has the built-in password: change it with 'passwd'\n");
    if (s.flags & SECURITY_STATUS_EXEC_OPEN) {
        printf("Execution control: OFF for this boot (execpolicy=off)\n");
        return 0;
    }
    printf("Programs may run from:\n  /bin              (the boot image, always)\n");
    struct security_place places[SECURITY_PLACES_MAX];
    long n = security_places(places, SECURITY_PLACES_MAX);
    for (long i = 0; i < n && i < SECURITY_PLACES_MAX; i++)
    {
        char volume[24] = "";
        if (places[i].volume != 0)      /* the volume's serial, as Windows shows it */
            snprintf(volume, sizeof volume, ", volume %04X-%04X", places[i].volume >> 16,
                     places[i].volume & 0xFFFF);
        printf("  %-17s (on %s%s%s)\n", places[i].path,
               places[i].device[0] ? places[i].device : "memory", volume,
               (places[i].flags & SECURITY_ALLOW_REMOVABLE) ? ", a removable disk" : "");
    }
    printf("Refused since boot: %u program start(s). 'security log' (root) shows them.\n",
           s.exec_refused);
    return 0;
}

static int show_log(long count)
{
    static struct security_event events[128];
    struct security_status s;
    if (security_status(&s) < 0)
        return 1;
    uint64_t after = s.last_event > (uint64_t)count ? s.last_event - (uint64_t)count : 0;
    long n = security_events(events, 128, after);
    if (n == -EPERM) {
        printf("security log: only root may read it ('sudo security log')\n");
        return 1;
    }
    if (n < 0) {
        printf("security log: %s\n", error_name((int)n));
        return 1;
    }
    for (long i = 0; i < n; i++) {
        const struct security_event *e = &events[i];
        char when[TIME_STRING_SIZE] = "(no clock)";
        if (e->time != 0) {
            struct date_time dt;
            time_from_unix(e->time, &dt);
            time_format(&dt, when);
        }
        printf("%s %-13s uid=%u %s%s%s\n", when, kind_name(e->kind), e->uid, e->subject,
               e->subject[0] ? ": " : "", e->detail);
    }
    if (n == 0)
        printf("(no security events since boot)\n");
    if (s.flags & SECURITY_STATUS_STORE)
        printf("Older events: %s/security.log\n", s.store);
    return 0;
}

static void explain(const char *what, int err)
{
    if (err == -EPERM)
        printf("%s: only root may change what may run ('sudo security ...'); a USB "
               "stick needs --removable\n", what);
    else if (err == -EEXIST)
        printf("%s: that place is allowed already\n", what);
    else if (err == -ENOSPC)
        printf("%s: already %d places; disallow one first\n", what, SECURITY_PLACES_MAX);
    else if (err == -EINVAL)
        printf("%s: not a place that can be allowed (not \"/\": that would be everything)\n",
               what);
    else
        printf("%s: %s\n", what, error_name(err));
}

static int usage(void)
{
    printf("Usage: security [allow PATH [--removable] | disallow PATH | check PATH |\n"
           "                log [COUNT] | report TEXT]\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc == 1)
        return show_status();
    const char *what = argv[1];
    if (strcmp(what, "allow") == 0 && (argc == 3 || argc == 4)) {
        uint32_t flags = 0;
        if (argc == 4) {
            if (strcmp(argv[3], "--removable") != 0)
                return usage();
            flags = SECURITY_ALLOW_REMOVABLE;
        }
        int err = security_allow(argv[2], flags);
        if (err < 0) {
            explain("security allow", err);
            return 1;
        }
        printf("Programs may run from %s now.\n", argv[2]);
        return 0;
    }
    if (strcmp(what, "disallow") == 0 && argc == 3) {
        int err = security_disallow(argv[2]);
        if (err == -ENOENT) {
            printf("security disallow: %s is not an allowed place ('security' lists them)\n",
                   argv[2]);
            return 1;
        }
        if (err < 0) {
            explain("security disallow", err);
            return 1;
        }
        printf("Programs may not run from %s any more.\n", argv[2]);
        return 0;
    }
    if (strcmp(what, "check") == 0 && argc == 3) {
        int err = security_check_exec(argv[2]);
        if (err == 0)
            printf("%s: a program there may run\n", argv[2]);
        else
            printf("%s: %s\n", argv[2], error_name(err));
        return err == 0 ? 0 : 1;
    }
    if (strcmp(what, "log") == 0 && argc <= 3) {
        long count = 30;
        if (argc == 3) {
            count = 0;
            for (const char *p = argv[2]; *p; p++) {
                if (*p < '0' || *p > '9' || count > 100000)
                    return usage();
                count = count * 10 + (*p - '0');
            }
        }
        return show_log(count > 128 ? 128 : count);
    }
    if (strcmp(what, "report") == 0 && argc >= 3) {
        char text[SECURITY_REPORT_MAX];
        size_t used = 0;
        for (int i = 2; i < argc && used < sizeof text; i++)
            used += (size_t)snprintf(text + used, sizeof text - used, "%s%s",
                                     i > 2 ? " " : "", argv[i]);
        if (used >= sizeof text)
            text[sizeof text - 1] = '\0';
        int err = security_report(text);
        if (err < 0) {
            printf("security report: %s\n", error_name(err));
            return 1;
        }
        printf("Added to the security log.\n");
        return 0;
    }
    return usage();
}

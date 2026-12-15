/*
 * firewall.c - the default-deny firewall for what comes in. firewall.h
 * says what passes and why; this file keeps the rules, answers the
 * questions udp.c, tcp.c and net.c ask for every packet, counts and
 * remembers drops, serves SYS_NET operations 48-55, and keeps the rules
 * in root's firewall.conf.
 *
 * THE HOT PATH (firewall_allows) is a walk over at most NET_FW_RULES_MAX
 * rules under a spinlock that is a leaf. It runs only for packets that
 * are not replies - a SYN to a listener, a datagram nobody asked for -
 * never for the segments of an existing connection.
 *
 * KEEPING THE RULES. Files can't be read or written with a spinlock held,
 * nor on the packet path, so a small kernel thread ("firewall") does it:
 *
 *   - LOADING: once /home is there, it reads firewall.conf (as root). The
 *     rules in the file replace the ones in memory - except temporary
 *     ones (the tests') and changes root made before the file could be
 *     read, which are kept and written back. When /home moves (homes in
 *     memory at boot, then a disk is found: homes_where() changes), the
 *     file is read again from the new place.
 *   - SAVING: a change marks the rules "unsaved" and wakes the thread,
 *     which writes the file with vfs_save_atomic (docs/SAFE_SAVING.md):
 *     firewall.conf.new completely and synced, then renamed over
 *     firewall.conf in one step. A power cut at any moment leaves the old
 *     file or the new one; a .new left behind is deleted at the next load
 *     (and the .old of a swap an older build began is finished or undone).
 *     A failed save - a full or read-only disk - is retried every
 *     FIREWALL_RETRY_MS; NET_FW_STATUS shows NET_FW_UNSAVED meanwhile. The
 *     rules in memory, the ones that filter, never depend on a save.
 *
 * FAILING SAFE (G7). Whatever happens to the file, the firewall that
 * comes out of reading it is never more open than its valid rules:
 *   - a file that can't be read (an I/O error, too big) is tried again
 *     later; until then the firewall stays as it is (at boot: on, no
 *     rules);
 *   - a file with ANY line that doesn't make sense (cut short, damaged,
 *     a key twice) keeps its valid rules, but the firewall is on and pings
 *     are off whatever it says: a damaged file may close ports, never
 *     switch the filter off;
 *   - a rule is taken only from a whole, quoted entry: a list cut short
 *     loses the rule it was cut in, never widens it.
 * Fault-injection tests (firewall_test.c) cut the power after every write
 * of a save and make the disk fail (read-only) at each, on FAT32, exFAT
 * and ext4, and read the rules back after each.
 *
 * THE FILE (the settings format, user/include/settings.h; only the
 * [firewall] section counts, other lines are ignored):
 *
 *   [firewall]
 *   enabled = true
 *   ping = false
 *   allow = ["tcp 80", "udp 5000-5010", "tcp 22 from 192.168.1.0/24"]
 *
 * Several "allow" lines add up: the kernel writes at most
 * FIREWALL_RULES_PER_LINE rules on each, so that every line stays within
 * the settings format's SETTINGS_LINE_MAX (64 of the longest rules on one
 * line would not; the old code wrote them so and could not read them
 * back - every rule was lost at the next boot). Reading takes lines up to
 * the file's own limit, so such a file is read again now.
 *
 * A line that can't be understood is skipped and logged - and since the
 * defaults are "on, no pings, no rules", a damaged file can only close
 * ports, never open them.
 */
#include "net/firewall.h"
#include "net/inet.h"
#include "fs/vfs.h"
#include "session/homes.h"
#include "proc/cred.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define STORE_MAX       (16u * 1024)    /* firewall.conf is never bigger      */
/* Rules per "allow" line written: 16 of the longest (47 bytes, quoted and
 * a ", " each: 51) and the key make 826 bytes, within SETTINGS_LINE_MAX. */
#define FIREWALL_RULES_PER_LINE 16

static struct spinlock fw_lock = SPINLOCK_INIT("firewall");
static struct wait_queue fw_wake = WAIT_QUEUE_INIT(fw_wake, "firewall");

/* Everything below: fw_lock. */
static struct {
    bool enabled, ping;
    struct net_fw_rule rules[NET_FW_RULES_MAX];
    bool temporary[NET_FW_RULES_MAX];   /* never saved (the tests')          */
    size_t count;
    uint64_t generation;
    uint64_t dropped_tcp, dropped_udp, dropped_icmp, allowed;
    /* The drop list: a ring, drops[newest] the latest. */
    struct net_fw_drop drops[NET_FW_DROPS_MAX];
    size_t drop_newest, drop_count;
    /* Keeping the rules. */
    bool loaded;                        /* the file (where it is now) was read */
    bool unsaved;                       /* a change isn't in the file yet      */
    bool changed_before_load;           /* root changed something meanwhile    */
    bool kick;                          /* the thread has work                 */
    char store[64];                     /* NET_FW_STATUS: where, or why not    */
} fw = {
    .enabled = true,                    /* default deny, from the first packet */
    .ping = false,
    .store = "not read yet",
};

static uint32_t prefix_mask(uint8_t prefix)
{
    return prefix == 0 ? 0 : prefix >= 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> prefix);
}

static bool rule_matches(const struct net_fw_rule *r, uint8_t protocol, uint32_t source,
                         uint16_t port)
{
    return r->protocol == protocol && port >= r->port_first && port <= r->port_last &&
           (source & prefix_mask(r->prefix)) == r->source;
}

/* A rule as it must be: what NET_FW_ADD accepts. */
static bool rule_valid(const struct net_fw_rule *r)
{
    return (r->protocol == FIREWALL_TCP || r->protocol == FIREWALL_UDP) && r->prefix <= 32 &&
           r->port_first != 0 && r->port_last >= r->port_first && r->reserved == 0 &&
           r->reserved2 == 0 && (r->source & ~prefix_mask(r->prefix)) == 0;
}

static bool rule_equal(const struct net_fw_rule *a, const struct net_fw_rule *b)
{
    return a->protocol == b->protocol && a->prefix == b->prefix &&
           a->port_first == b->port_first && a->port_last == b->port_last &&
           a->source == b->source;
}

/* ---------------------------------------------------------- the checks -- */

bool firewall_allows(uint8_t protocol, uint32_t source, uint16_t port)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    bool allowed = !fw.enabled;
    for (size_t i = 0; i < fw.count && !allowed; i++)
        allowed = rule_matches(&fw.rules[i], protocol, source, port);
    if (allowed && fw.enabled)
        fw.allowed++;
    spin_unlock_irqrestore(&fw_lock, flags);
    return allowed;
}

bool firewall_allows_ping(void)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    bool allowed = !fw.enabled || fw.ping;
    spin_unlock_irqrestore(&fw_lock, flags);
    return allowed;
}

int firewall_check(uint8_t protocol, uint16_t port)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    int answer = fw.enabled ? NET_FW_CHECK_BLOCKED : NET_FW_CHECK_ALLOWED;
    for (size_t i = 0; i < fw.count && answer != NET_FW_CHECK_ALLOWED; i++) {
        const struct net_fw_rule *r = &fw.rules[i];
        if (r->protocol == protocol && port >= r->port_first && port <= r->port_last)
            answer = r->prefix == 0 ? NET_FW_CHECK_ALLOWED : NET_FW_CHECK_SOME;
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    return answer;
}

void firewall_dropped(uint8_t protocol, uint32_t source, uint16_t source_port,
                      uint32_t destination, uint16_t destination_port)
{
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    if (protocol == FIREWALL_TCP)
        fw.dropped_tcp++;
    else if (protocol == FIREWALL_UDP)
        fw.dropped_udp++;
    else
        fw.dropped_icmp++;
    /* The same knock again (a retransmitted SYN, a scan's next probe of
     * the same port) adds to the newest entry instead of pushing older
     * ones out. The source port is not compared: it changes with every
     * new attempt. */
    struct net_fw_drop *d = &fw.drops[fw.drop_newest];
    if (fw.drop_count > 0 && d->protocol == protocol && d->source == source &&
        d->destination == destination && d->destination_port == destination_port &&
        d->count < UINT32_MAX) {
        d->count++;
        d->uptime_ms = now;
        d->source_port = source_port;
    } else {
        if (fw.drop_count > 0)
            fw.drop_newest = (fw.drop_newest + 1) % NET_FW_DROPS_MAX;
        if (fw.drop_count < NET_FW_DROPS_MAX)
            fw.drop_count++;
        fw.drops[fw.drop_newest] = (struct net_fw_drop){
            .uptime_ms = now, .source = source, .destination = destination,
            .source_port = source_port, .destination_port = destination_port,
            .protocol = protocol, .count = 1,
        };
    }
    spin_unlock_irqrestore(&fw_lock, flags);
}

/* ------------------------------------------------------------ changes -- */

/* Who made a change, for the log. */
static void describe_caller(char *out, size_t size)
{
    struct cred me = cred_current();
    struct process *p = process_current();
    if (p != NULL)
        ksnprintf(out, size, "uid %u (pid %ld)", me.uid, p->pid);
    else
        ksnprintf(out, size, "the kernel");
}

/* fw_lock held: something changed that should be in the file. */
static void changed_locked(bool persist)
{
    fw.generation++;
    if (!persist)
        return;
    fw.unsaved = true;
    if (!fw.loaded)
        fw.changed_before_load = true;
    fw.kick = true;
}

/* Wakes with fw_lock held: waking needs interrupts off (sched/wait.h),
 * and the thread waits on fw_wake under this lock, so no kick is lost.
 * The old code woke after the unlock, with interrupts on: the first
 * saved rule a program added (as root) panicked the kernel. No test ran
 * a program as root that added one until nettest did (K109's change). */
static void wake_thread(void)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    if (fw.kick)
        wait_queue_wake_all(&fw_wake);
    spin_unlock_irqrestore(&fw_lock, flags);
}

int firewall_add(const struct net_fw_rule *rule, bool persist)
{
    if (!rule_valid(rule))
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    int err = 0;
    for (size_t i = 0; i < fw.count && err == 0; i++)
        if (rule_equal(&fw.rules[i], rule))
            err = -EEXIST;
    if (err == 0 && fw.count >= NET_FW_RULES_MAX)
        err = -ENOSPC;
    if (err == 0) {
        fw.rules[fw.count] = *rule;
        fw.temporary[fw.count] = !persist;
        fw.count++;
        changed_locked(persist);
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    /* Temporary rules are the kernel tests' own: not worth the log. */
    if (err == 0 && persist) {
        char text[NET_FW_RULE_TEXT_MAX], who[48];
        net_fw_rule_format(rule, text, sizeof text);
        describe_caller(who, sizeof who);
        klog_info("Firewall: %s allowed %s", who, text);
        wake_thread();
    }
    return err;
}

int firewall_remove(const struct net_fw_rule *rule)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    int err = -ENOENT;
    bool persist = true;
    for (size_t i = 0; i < fw.count; i++) {
        if (rule_equal(&fw.rules[i], rule)) {
            persist = !fw.temporary[i];
            /* Keep the order (it is how `firewall status` lists them). */
            for (size_t j = i + 1; j < fw.count; j++) {
                fw.rules[j - 1] = fw.rules[j];
                fw.temporary[j - 1] = fw.temporary[j];
            }
            fw.count--;
            changed_locked(persist);
            err = 0;
            break;
        }
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    if (err == 0 && persist) {
        char text[NET_FW_RULE_TEXT_MAX], who[48];
        net_fw_rule_format(rule, text, sizeof text);
        describe_caller(who, sizeof who);
        klog_info("Firewall: %s no longer allows %s", who, text);
        wake_thread();
    }
    return err;
}

int firewall_set(uint32_t option, bool on, bool persist)
{
    if (option != NET_FW_OPT_ENABLED && option != NET_FW_OPT_PING)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    bool *field = option == NET_FW_OPT_ENABLED ? &fw.enabled : &fw.ping;
    bool was = *field;
    *field = on;
    if (was != on)
        changed_locked(persist);
    spin_unlock_irqrestore(&fw_lock, flags);
    if (was != on && persist) {
        char who[48];
        describe_caller(who, sizeof who);
        if (option == NET_FW_OPT_ENABLED && !on)
            klog_warn("Firewall: %s switched the firewall OFF - every port is open", who);
        else if (option == NET_FW_OPT_ENABLED)
            klog_info("Firewall: %s switched the firewall on", who);
        else
            klog_info("Firewall: %s %s pings", who, on ? "allowed" : "blocked");
        wake_thread();
    }
    return 0;
}

int firewall_allow_temporary(uint8_t protocol, uint16_t first, uint16_t last)
{
    struct net_fw_rule r = { .protocol = protocol, .port_first = first, .port_last = last };
    return firewall_add(&r, false);
}

int firewall_remove_temporary(uint8_t protocol, uint16_t first, uint16_t last)
{
    struct net_fw_rule r = { .protocol = protocol, .port_first = first, .port_last = last };
    return firewall_remove(&r);
}

void firewall_get_status(struct net_fw_status *out)
{
    memset(out, 0, sizeof *out);
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    out->flags = (fw.enabled ? NET_FW_ENABLED : 0) | (fw.ping ? NET_FW_PING : 0) |
                 (fw.loaded ? NET_FW_LOADED : 0) | (fw.unsaved ? NET_FW_UNSAVED : 0);
    out->rules = (uint32_t)fw.count;
    out->generation = fw.generation;
    out->dropped_tcp = fw.dropped_tcp;
    out->dropped_udp = fw.dropped_udp;
    out->dropped_icmp = fw.dropped_icmp;
    out->allowed = fw.allowed;
    strlcpy(out->store, fw.store, sizeof out->store);
    spin_unlock_irqrestore(&fw_lock, flags);
}

size_t firewall_get_rules(struct net_fw_rule *out, size_t max)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    size_t count = fw.count;
    for (size_t i = 0; i < count && i < max; i++)
        out[i] = fw.rules[i];
    spin_unlock_irqrestore(&fw_lock, flags);
    return count;
}

size_t firewall_get_drops(struct net_fw_drop *out, size_t max)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    size_t count = fw.drop_count;
    for (size_t i = 0; i < count && i < max; i++)
        out[i] = fw.drops[(fw.drop_newest + NET_FW_DROPS_MAX - i) % NET_FW_DROPS_MAX];
    spin_unlock_irqrestore(&fw_lock, flags);
    return count;
}

void firewall_clear_counters(void)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    fw.dropped_tcp = fw.dropped_udp = fw.dropped_icmp = fw.allowed = 0;
    fw.drop_count = 0;
    fw.drop_newest = 0;
    spin_unlock_irqrestore(&fw_lock, flags);
}

/* ------------------------------------------------- the file, as text -- */

/* Append to out[*n..size), always '\0'-terminated; *n counts what was
 * wanted, so *n >= size means it was cut off. */
static void put(char *out, size_t size, size_t *n, const char *text)
{
    for (; *text; text++, (*n)++)
        if (*n + 1 < size)
            out[*n] = *text;
    if (size > 0)
        out[*n < size ? *n : size - 1] = '\0';
}

size_t firewall_format(char *out, size_t size, bool enabled, bool ping,
                       const struct net_fw_rule *rules, size_t count)
{
    size_t n = 0;
    if (size > 0)
        out[0] = '\0';
    put(out, size, &n,
        "# The firewall: what may reach this machine from the network.\n"
        "# Written by the kernel whenever root changes the rules with the\n"
        "# `firewall` program (or Settings > Network); read at boot.\n"
        "# Everything not allowed here is dropped, except replies to this\n"
        "# machine's own traffic.\n"
        "[firewall]\n");
    put(out, size, &n, enabled ? "enabled = true\n" : "enabled = false\n");
    put(out, size, &n, ping ? "ping = true\n" : "ping = false\n");
    /* "allow = []" when there are none: the file says so, rather than
     * leaving the reader to guess. */
    size_t i = 0;
    do {
        put(out, size, &n, "allow = [");
        for (size_t k = 0; k < FIREWALL_RULES_PER_LINE && i < count; k++, i++) {
            char text[NET_FW_RULE_TEXT_MAX];
            net_fw_rule_format(&rules[i], text, sizeof text);
            put(out, size, &n, k > 0 ? ", \"" : "\"");
            put(out, size, &n, text);
            put(out, size, &n, "\"");
        }
        put(out, size, &n, "]\n");
    } while (i < count);
    return n;
}

static bool blank(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

static const char *skip_blanks(const char *p, const char *end)
{
    while (p < end && blank(*p))
        p++;
    return p;
}

/* A boolean as the settings library writes and reads it. */
static bool parse_bool(const char *p, const char *end, bool *out)
{
    size_t n = (size_t)(end - p);
    static const struct { const char *word; bool value; } words[] = {
        { "true", true }, { "yes", true }, { "on", true },
        { "false", false }, { "no", false }, { "off", false },
    };
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++) {
        if (strlen(words[i].word) == n && memcmp(words[i].word, p, n) == 0) {
            *out = words[i].value;
            return true;
        }
    }
    return false;
}

/* The list of an "allow" line: ["tcp 80", "udp 53"]. Adds the rules;
 * false when something in it can't be understood (the good ones before
 * and after still count). */
static bool parse_allow(const char *p, const char *end, struct net_fw_rule *rules, size_t max,
                        size_t *count)
{
    bool ok = true;
    if (p >= end || *p != '[')
        return false;
    p++;
    for (;;) {
        p = skip_blanks(p, end);
        if (p < end && *p == ']')
            return ok && skip_blanks(p + 1, end) == end;
        if (p >= end || *p != '"')
            return false;
        const char *start = ++p;
        while (p < end && *p != '"' && *p != '\\')
            p++;
        if (p >= end || *p != '"')
            return false;                       /* unterminated, or an escape */
        char text[NET_FW_RULE_TEXT_MAX];
        size_t n = (size_t)(p - start);
        struct net_fw_rule r;
        if (n < sizeof text) {
            memcpy(text, start, n);
            text[n] = '\0';
        }
        if (n >= sizeof text || !net_fw_rule_parse(text, &r)) {
            ok = false;
        } else {
            bool have = false;
            for (size_t i = 0; i < *count; i++)
                have |= rule_equal(&rules[i], &r);
            if (!have && *count < max)
                rules[(*count)++] = r;
            else if (!have)
                ok = false;                     /* more than NET_FW_RULES_MAX */
        }
        p = skip_blanks(p + 1, end);
        if (p < end && *p == ',')
            p++;
        else if (p >= end || *p != ']')
            return false;
    }
}

size_t firewall_parse(const char *text, size_t length, bool *enabled, bool *ping,
                      struct net_fw_rule *rules, size_t max, size_t *count)
{
    size_t problems = 0;
    bool in_section = false, seen_enabled = false, seen_ping = false;
    *count = 0;
    /* Lines may be as long as the file (bounded by the caller: STORE_MAX
     * on disk); an "allow" line of an older build is longer than
     * SETTINGS_LINE_MAX. */
    const char *p = text, *end = text + length;
    while (p < end) {
        const char *line = p;
        while (p < end && *p != '\n')
            p++;
        const char *line_end = p;
        if (p < end)
            p++;                                /* the '\n' */
        /* A comment runs from '#' or ';' outside quotes to the end. */
        bool quoted = false;
        for (const char *q = line; q < line_end; q++) {
            if (*q == '"')
                quoted = !quoted;
            else if (!quoted && (*q == '#' || *q == ';')) {
                line_end = q;
                break;
            }
        }
        const char *q = skip_blanks(line, line_end);
        while (line_end > q && blank(line_end[-1]))
            line_end--;
        if (q == line_end)
            continue;
        if (*q == '[') {
            in_section = line_end - q == 10 && memcmp(q, "[firewall]", 10) == 0;
            continue;
        }
        if (!in_section)
            continue;
        const char *key = q;
        while (q < line_end && !blank(*q) && *q != '=')
            q++;
        size_t key_length = (size_t)(q - key);
        q = skip_blanks(q, line_end);
        if (q >= line_end || *q != '=') {
            problems++;
            continue;
        }
        q = skip_blanks(q + 1, line_end);
        bool ok;
        /* "enabled" or "ping" twice: which one did root mean? A problem
         * (the caller then fails safe); the later one is not taken. */
        if (key_length == 7 && memcmp(key, "enabled", 7) == 0) {
            ok = !seen_enabled && parse_bool(q, line_end, enabled);
            seen_enabled = true;
        } else if (key_length == 4 && memcmp(key, "ping", 4) == 0) {
            ok = !seen_ping && parse_bool(q, line_end, ping);
            seen_ping = true;
        } else if (key_length == 5 && memcmp(key, "allow", 5) == 0) {
            ok = parse_allow(q, line_end, rules, max, count);
        } else {
            ok = true;                          /* a key we don't know: kept, ignored */
        }
        if (!ok)
            problems++;
    }
    return problems;
}

/* -------------------------------------------------- the file, on disk -- */

static void set_store_text(const char *text)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    strlcpy(fw.store, text, sizeof fw.store);
    spin_unlock_irqrestore(&fw_lock, flags);
}

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

/* The folder the file lives in exists (root's Settings may not yet: then
 * its parent, root's home, must, and the folder is made). */
static bool store_folder_ready(void)
{
    if (exists("/home/root/Settings"))
        return true;
    return exists("/home/root") && vfs_mkdir("/home/root/Settings") == 0;
}

/* A save interrupted by a crash (the header): finish or undo it. With
 * vfs_save_atomic only a .new can be left (deleted: the file itself is
 * whole, old or new); a .old is from an older build's swap. On a disk
 * that takes no writes nothing here succeeds, and nothing needs to: the
 * file is read as it is. */
static void store_recover(const char *conf)
{
    char fresh[FILE_PATH_MAX], old[FILE_PATH_MAX];
    if ((size_t)ksnprintf(fresh, sizeof fresh, "%s.new", conf) >= sizeof fresh ||
        (size_t)ksnprintf(old, sizeof old, "%s.old", conf) >= sizeof old)
        return;                                 /* (no such names can exist) */
    if (exists(conf)) {
        vfs_unlink(fresh);
        vfs_unlink(old);
    } else if (exists(old) && exists(fresh)) {
        if (vfs_rename(fresh, conf) == 0)
            vfs_unlink(old);
    } else if (exists(old)) {
        vfs_rename(old, conf);
    } else if (exists(fresh)) {
        vfs_unlink(fresh);
    }
}

int firewall_store_read(const char *path, struct firewall_saved *out)
{
    memset(out, 0, sizeof *out);
    out->enabled = true;                        /* what no file means */
    store_recover(path);
    void *data = NULL;
    size_t size = 0;
    int err = vfs_read_whole(path, STORE_MAX, &data, &size);
    if (err < 0)
        return err;
    out->problems = firewall_parse(data, size, &out->enabled, &out->ping, out->rules,
                                   NET_FW_RULES_MAX, &out->count);
    kfree(data);
    if (out->problems > 0) {
        /* Fail safe (the header): the valid rules, but on and no pings. */
        out->forced_on = !out->enabled || out->ping;
        out->enabled = true;
        out->ping = false;
    }
    return 0;
}

/* Read the file (as root; firewall thread). 0, or an error: try later. */
static int store_load(void)
{
    struct firewall_saved *file = kmalloc(sizeof *file);
    if (file == NULL)
        return -ENOMEM;
    struct cred saved = cred_begin_system_work();
    int err = store_folder_ready() ? 0 : -ENOENT;
    if (err == 0)
        err = firewall_store_read(FIREWALL_STORE_PATH, file);
    cred_end_system_work(saved);
    bool had_file = err == 0;
    if (err == -ENOENT && exists("/home/root/Settings")) {
        err = 0;                                /* no file yet: nothing saved */
    } else if (err < 0) {
        kfree(file);                            /* the firewall stays as it is */
        return err;
    }

    uint64_t flags = spin_lock_irqsave(&fw_lock);
    if (had_file && !fw.changed_before_load) {
        /* The file wins; temporary rules (the tests') stay. */
        struct net_fw_rule keep[NET_FW_RULES_MAX];
        size_t kept = 0;
        for (size_t i = 0; i < fw.count; i++)
            if (fw.temporary[i])
                keep[kept++] = fw.rules[i];
        fw.count = 0;
        for (size_t i = 0; i < file->count && fw.count < NET_FW_RULES_MAX; i++) {
            fw.rules[fw.count] = file->rules[i];
            fw.temporary[fw.count++] = false;
        }
        for (size_t i = 0; i < kept && fw.count < NET_FW_RULES_MAX; i++) {
            fw.rules[fw.count] = keep[i];
            fw.temporary[fw.count++] = true;
        }
        fw.enabled = file->enabled;
        fw.ping = file->ping;
        fw.unsaved = false;
        fw.generation++;
    } else if (fw.changed_before_load) {
        fw.unsaved = true;                      /* root's newer changes go in */
    }
    fw.changed_before_load = false;
    fw.loaded = true;
    bool now_enabled = fw.enabled;
    size_t now_count = fw.count;
    spin_unlock_irqrestore(&fw_lock, flags);

    if (had_file && file->problems > 0)
        klog_warn("Firewall: %s has %lu line(s) that don't make sense; skipped them%s",
                  FIREWALL_STORE_PATH, (uint64_t)file->problems,
                  file->forced_on ? " - and kept the firewall on, pings blocked, whatever "
                                    "the damaged file says" : "");
    kfree(file);
    if (!now_enabled)
        klog_warn("Firewall: OFF (as saved) - every port is open to the network");
    else
        klog_info("Firewall: on, %lu rule(s)%s", (uint64_t)now_count,
                  had_file ? "" : " (nothing saved yet)");
    return 0;
}

int firewall_store_write(const char *path, bool enabled, bool ping,
                         const struct net_fw_rule *rules, size_t count)
{
    char *text = kmalloc(STORE_MAX);
    if (text == NULL)
        return -ENOMEM;
    size_t n = firewall_format(text, STORE_MAX, enabled, ping, rules, count);
    /* path.new, synced, then in the old file's place in one step: a power
     * cut leaves the old rules or the new ones, never none. */
    int err = n >= STORE_MAX ? -EFBIG           /* (64 rules always fit) */
            : vfs_save_atomic(path, text, n, FILE_MODE_OWNER_R | FILE_MODE_OWNER_W);
    kfree(text);
    return err;
}

/* Write the file (firewall thread). 0 or an error: try later. */
static int store_save(void)
{
    struct net_fw_rule *rules = kcalloc(NET_FW_RULES_MAX, sizeof *rules);
    if (rules == NULL)
        return -ENOMEM;
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    size_t count = 0;
    for (size_t i = 0; i < fw.count; i++)
        if (!fw.temporary[i])
            rules[count++] = fw.rules[i];
    bool enabled = fw.enabled, ping = fw.ping;
    uint64_t generation = fw.generation;
    spin_unlock_irqrestore(&fw_lock, flags);

    struct cred saved = cred_begin_system_work();
    int err = store_folder_ready() ? 0 : -ENOENT;
    if (err == 0) {
        store_recover(FIREWALL_STORE_PATH);     /* what an older build left */
        err = firewall_store_write(FIREWALL_STORE_PATH, enabled, ping, rules, count);
    }
    cred_end_system_work(saved);
    kfree(rules);
    if (err == 0) {
        flags = spin_lock_irqsave(&fw_lock);
        if (fw.generation == generation)
            fw.unsaved = false;                 /* (else a newer change waits) */
        spin_unlock_irqrestore(&fw_lock, flags);
    }
    return err;
}

/* The firewall thread: loads the rules when /home is (newly) there,
 * saves them when they changed. Sleeps FIREWALL_RETRY_MS or until woken. */
static int firewall_thread(void *unused)
{
    (void)unused;
    char homes[FILE_PATH_MAX] = "", now_homes[FILE_PATH_MAX];
    bool warned = false;
    for (;;) {
        if (vfs_mounted_at("/") != NULL) {
            homes_where(now_homes, sizeof now_homes);
            uint64_t flags = spin_lock_irqsave(&fw_lock);
            if (strcmp(homes, now_homes) != 0) {
                fw.loaded = false;              /* /home moved: read it there */
                strlcpy(homes, now_homes, sizeof homes);
            }
            bool loaded = fw.loaded, unsaved = fw.unsaved;
            spin_unlock_irqrestore(&fw_lock, flags);
            int err = 0;
            if (!loaded) {
                err = store_load();
                if (err == 0) {
                    flags = spin_lock_irqsave(&fw_lock);
                    unsaved = fw.unsaved;
                    spin_unlock_irqrestore(&fw_lock, flags);
                }
            }
            if (err == 0 && unsaved)
                err = store_save();
            if (err == 0) {
                set_store_text(homes[0] ? FIREWALL_STORE_PATH
                                        : FIREWALL_STORE_PATH " (in memory)");
                warned = false;
            } else {
                char why[64];
                ksnprintf(why, sizeof why, "can't use %s yet (%s)", "firewall.conf",
                          error_name(err));
                set_store_text(why);
                if (!warned && err != -ENOENT)
                    klog_warn("Firewall: %s; will retry", why);
                warned = true;
            }
        }
        uint64_t flags = spin_lock_irqsave(&fw_lock);
        if (!fw.kick)
            wait_queue_wait(&fw_wake, &fw_lock, timer_deadline_ms(FIREWALL_RETRY_MS));
        fw.kick = false;
        spin_unlock_irqrestore(&fw_lock, flags);
    }
    return 0;
}

void firewall_init(void)
{
    struct thread *t = thread_create("firewall", firewall_thread, NULL);
    if (t == NULL) {
        /* Filtering still works (deny, no rules); they just can't be kept. */
        klog_warn("Firewall: no memory for its thread; rules won't be loaded or saved");
        set_store_text("not kept: no firewall thread");
        return;
    }
    thread_detach(t);
}

/* ------------------------------------------------- SYS_NET 48-55 -- */

static bool caller_is_root(void)
{
    struct cred me = cred_current();
    return cred_is_root(&me);
}

int64_t firewall_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3)
{
    (void)a3;
    switch (op) {
    case NET_FW_STATUS: {
        struct net_fw_status status;
        firewall_get_status(&status);
        return copy_to_user((void *)a1, &status, sizeof status) < 0 ? -EFAULT : 0;
    }
    case NET_FW_RULES: {
        uint64_t max = a2 > NET_FW_RULES_MAX ? NET_FW_RULES_MAX : a2;
        if (max > 0 && !user_range_ok(a1, max * sizeof(struct net_fw_rule)))
            return -EFAULT;
        struct net_fw_rule rules[NET_FW_RULES_MAX];
        size_t total = firewall_get_rules(rules, max);
        size_t n = total < max ? total : (size_t)max;
        if (n > 0 && copy_to_user((void *)a1, rules, n * sizeof rules[0]) < 0)
            return -EFAULT;
        return (int64_t)total;
    }
    case NET_FW_ADD:
    case NET_FW_REMOVE: {
        if (!caller_is_root())
            return -EPERM;
        struct net_fw_rule rule;
        if (copy_from_user(&rule, (const void *)a1, sizeof rule) < 0)
            return -EFAULT;
        if (!rule_valid(&rule))
            return -EINVAL;
        return op == NET_FW_ADD ? firewall_add(&rule, true) : firewall_remove(&rule);
    }
    case NET_FW_SET:
        if (!caller_is_root())
            return -EPERM;
        if (a2 > 1 || (a1 != NET_FW_OPT_ENABLED && a1 != NET_FW_OPT_PING))
            return -EINVAL;
        return firewall_set((uint32_t)a1, a2 == 1, true);
    case NET_FW_DROPS: {
        uint64_t max = a2 > NET_FW_DROPS_MAX ? NET_FW_DROPS_MAX : a2;
        if (max > 0 && !user_range_ok(a1, max * sizeof(struct net_fw_drop)))
            return -EFAULT;
        struct net_fw_drop drops[NET_FW_DROPS_MAX];
        size_t total = firewall_get_drops(drops, max);
        size_t n = total < max ? total : (size_t)max;
        if (n > 0 && copy_to_user((void *)a1, drops, n * sizeof drops[0]) < 0)
            return -EFAULT;
        return (int64_t)total;
    }
    case NET_FW_CHECK:
        if ((a1 != FIREWALL_TCP && a1 != FIREWALL_UDP) || a2 == 0 || a2 > 65535)
            return -EINVAL;
        return firewall_check((uint8_t)a1, (uint16_t)a2);
    case NET_FW_CLEAR: {
        if (!caller_is_root())
            return -EPERM;
        firewall_clear_counters();
        char who[48];
        describe_caller(who, sizeof who);
        klog_info("Firewall: %s cleared the counters", who);
        return 0;
    }
    default:
        return -EINVAL;
    }
}

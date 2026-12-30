/*
 * firewall_test.c - firewall.conf (G7, version 2 in G7b, version 3 with
 * each app's network cap in K412, version 4 with its checksum in K404,
 * version 5 with the guard's switch and allow-list in K413; the last
 * good copy in K419):
 * its text, and the file on disk under faults. (The rule model itself, profiles,
 * outgoing rules, timed rules, explain and the record: firewall_rules_test.c.)
 *
 * The rules in memory filter; firewall.conf only carries them across a
 * reboot. What these tests prove is the promise of firewall_conf.c
 * FAILING SAFE: whatever happens to the file - cut short, damaged, a save
 * cut by a power failure at any write, a disk that turns read-only in the
 * middle of a save - the firewall read back from it is never more open
 * than the valid rules: the old rules or the new ones exactly, or fewer
 * (and then, if a rule may be lost, apps strict), never a rule nobody
 * wrote, never "off" or "pings on" from a damaged file.
 *
 *  firewall_conf_cut_short_anywhere_is_never_more_open
 *      the text the kernel writes, cut after every byte and parsed: never
 *      a rule not written, never off or pings; a prefix that lost a rule
 *      knows it (a rule problem)
 *  firewall_conf_keeps_256_of_the_longest_rules
 *      every rule and Home network that fits, each line within the
 *      settings format's 1,024 bytes (a G7 build once wrote one long line
 *      and lost every rule at the next boot)
 *  firewall_conf_keeps_each_apps_cap
 *      K412: caps written and read back exactly; a version 2 file (no
 *      caps) read clean and marked for saving again; damaged cap entries,
 *      a wrong or missing count, an app twice, too many: problems (forced
 *      on, no pings) but not a rule's
 *  firewall_app_caps_are_kept_across_a_reload
 *      K412: a cap set as NET_APP_CAP sets it is written by the firewall
 *      thread, comes back when the file is read again as at boot, and is
 *      gone from the file when taken away
 *  firewall_shutdown_keeps_the_last_change_and_then_writes_nothing
 *      K1079: firewall_shutdown waits for the thread's save, writes what
 *      is still unsaved itself, and from then on the thread opens no
 *      file (the volumes are being unmounted)
 *  firewall_conf_checksum_tells_bit_rot_from_the_file_written
 *      K404: one bit flipped anywhere in the text the kernel writes - in
 *      a rule that still reads as a rule too - is damage that may have
 *      cost a rule (strict); a version 4 file without its checksum, with a
 *      damaged one, two, or text after it, likewise; an older file
 *      without one reads clean, and one with a checksum is checked
 *  firewall_conf_reads_a_g7_file_as_home_rules
 *      migration: G7's "allow" lines (one of them 2,700 bytes long) become
 *      "allow in ... profile home", and are written back as version 2
 *  firewall_rule_text_reads_back_what_it_writes
 *      the rule text of abi/net.h: canonical forms, and what it refuses
 *  firewall_store_read_fails_safe
 *      on the RAM file system: damaged files (forced on, no pings, strict
 *      when a rule may be lost: a damaged entry, a wrong count, a damaged
 *      key, a version from the future, a timed rule), a key twice, root's
 *      clean "off", damaged networks
 *  firewall_store_read_finishes_or_undoes_a_cut_save
 *      the leftovers of a cut save (.new, .old), a file too big
 *  firewall_save_survives_power_cuts_{fat32,exfat,ext4}
 *      firewall_store_write (vfs_save_atomic: write, sync, rename) with
 *      the disk's writes cut after request 0, 1, 2, ... until one run
 *      loses none - each cut both ways: the writes past it dropped (the
 *      power gone) and failing (the disk turns read-only: the save's
 *      error paths run, and the rules are read back from the read-only
 *      volume before the "reboot"). After each cut the volume is checked
 *      and repaired by its own checker, mounted again, and
 *      firewall_store_read must give the old rules or the new ones,
 *      exactly. Over an old file, and as the first save (no file before:
 *      none, or the new one). The rules are of every kind.
 *  firewall_restore_blocks_gives_back_only_block_rules
 *      K419: the last good copy's block rules the damaged text lost are
 *      added, nothing else (no allow rule, none twice, the limit kept)
 *  firewall_damaged_conf_gets_its_block_rules_back_from_the_last_good_copy
 *      K419: the thread writes firewall.conf.last-good with every save;
 *      a damaged firewall.conf (a block rule's entry damaged; a hand edit
 *      that deletes one) gets the block rule back from it, and stays in
 *      the safe mode (forced, strict, NET_FW_RESTORED) until root's next
 *      change; a damaged copy gives nothing back
 *  firewall_an_unreadable_last_good_copy_is_never_written_over
 *      K419 review, K511: the copy unreadable after a damage is not
 *      written over, root's changes included, over a reboot too (the
 *      mark firewall.conf.keep-good); the first load that reads it gives
 *      its block back into the whole file, once, and takes the mark off
 */
#include "test/ktest.h"
#include "test/ktest_disk.h"
#include "net/firewall.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "sched/thread.h"
#include "abi/file.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"

#define MOUNT          "/tmp/ktfw"
#define CONF           MOUNT "/firewall.conf"
#define RAM_CONF       "/tmp/ktfw-ram.conf"
#define FAT_SECTORS    (40u * 2048)           /* FAT32 needs 65525 clusters */
#define SMALL_SECTORS  (16u * 2048)
#define MAX_CUTS       2000u                  /* a save that never ends: a bug */

/* ------------------------------------------------------------ helpers -- */

/* `n` different rules; set `seed` 1 or 2 gives two sets with nothing in
 * common. Every kind: allow in, allow out for an app, block both; every
 * fourth from a network, every eighth for a Public network only. */
static size_t make_rules(struct net_fw_rule2 *rules, size_t n, unsigned seed)
{
    memset(rules, 0, n * sizeof *rules);
    for (size_t i = 0; i < n; i++) {
        struct net_fw_rule2 *r = &rules[i];
        r->action = i % 5 == 4 ? NET_FW_BLOCK : NET_FW_ALLOW;
        r->direction = r->action == NET_FW_BLOCK ? NET_FW_BOTH : i % 3 == 2 ? NET_FW_OUT
                                                                            : NET_FW_IN;
        r->protocol = i % 2 ? NET_FW_PROTO_UDP : NET_FW_PROTO_TCP;
        r->port_first = (uint16_t)(1000 * seed + 10 * i);
        r->port_last = (uint16_t)(r->port_first + i % 3);
        r->profiles = i % 8 == 7 ? NET_FW_PROFILE_PUBLIC
                    : net_fw_default_profiles(r->action, r->direction);
        if (i % 4 == 0) {
            r->prefix = 24;
            r->peer = 0x0A000000u | (uint32_t)(seed << 16) | (uint32_t)(i << 8);
        }
        if (r->direction == NET_FW_OUT) {
            r->subject_kind = NET_FW_SUBJECT_APP;
            ksnprintf(r->subject, sizeof r->subject, "app-%u-%lu", seed, (unsigned long)i);
        }
    }
    return n;
}

static bool rule_in(const struct net_fw_rule2 *r, const struct net_fw_rule2 *set, size_t count)
{
    for (size_t i = 0; i < count; i++)
        if (net_fw_rule2_same(r, &set[i]))
            return true;
    return false;
}

static bool same_rules(const struct net_fw_rule2 *a, const struct net_fw_rule2 *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!net_fw_rule2_same(&a[i], &b[i]))
            return false;
    return true;
}

/* Does `got` say exactly enabled/ping/rules? */
static bool same_state(const struct firewall_saved *got, bool enabled, bool ping,
                       const struct net_fw_rule2 *rules, size_t count)
{
    return got->problems == 0 && got->conf.enabled == enabled && got->conf.ping == ping &&
           !got->conf.strict && got->conf.count == count &&
           same_rules(got->conf.rules, rules, count);
}

static int write_text(const char *path, const char *text, size_t length)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, text, length);
    vfs_close(f);
    return n < 0 ? (int)n : (size_t)n == length ? 0 : -EIO;
}

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

/* ------------------------------------------------------- the text -- */

static struct firewall_conf conf_a, conf_b;

KTEST(firewall_conf_cut_short_anywhere_is_never_more_open)
{
    memset(&conf_a, 0, sizeof conf_a);
    conf_a.count = make_rules(conf_a.rules, 40, 1);
    conf_a.enabled = true;
    /* Caps too (K412): a cut never makes one up, and one lost shows. */
    conf_a.cap_count = 20;
    for (size_t i = 0; i < conf_a.cap_count; i++) {
        ksnprintf(conf_a.caps[i].app, sizeof conf_a.caps[i].app, "app-%lu", (unsigned long)i);
        conf_a.caps[i].bytes = NET_APP_CAP_MIN + i * 1000;
    }
    char *text = kmalloc(FIREWALL_STORE_MAX);
    KCHECK(text != NULL);
    size_t n = firewall_format(text, FIREWALL_STORE_MAX, &conf_a);
    KCHECK(n < FIREWALL_STORE_MAX);
    const char *version = strstr(text, "version = 6\n");
    KCHECK(version != NULL);
    size_t version_end = (size_t)(version - text) + 12;
    bool bad = false;
    size_t last = 0, problems_at_end = 1;
    for (size_t cut = 0; cut <= n && !bad; cut++) {
        conf_b.enabled = true;
        conf_b.ping = false;
        conf_b.strict = false;
        struct firewall_parse_info info;
        size_t problems = firewall_parse(text, cut, &conf_b, &info);
        /* The text says "on, no pings": no prefix of it says otherwise,
         * every rule read is one of the rules written, and a prefix that
         * lost a rule knows it (a rule problem: strict when loaded). */
        bad = !conf_b.enabled || conf_b.ping || conf_b.count > conf_a.count ||
              conf_b.cap_count > conf_a.cap_count;
        for (size_t i = 0; i < conf_b.count && !bad; i++)
            bad = !rule_in(&conf_b.rules[i], conf_a.rules, conf_a.count);
        for (size_t i = 0; i < conf_b.cap_count && !bad; i++)
            bad = memcmp(&conf_b.caps[i], &conf_a.caps[i], sizeof conf_b.caps[i]) != 0;
        if (!bad && conf_b.count < conf_a.count && cut >= version_end &&
            info.rule_problems == 0)
            bad = true;
        if (!bad && conf_b.cap_count < conf_a.cap_count && cut >= version_end && problems == 0)
            bad = true;
        if (bad)
            kprintf("\n      cut at %lu: more open than the text (%lu rules, %lu problems)",
                    (unsigned long)cut, (unsigned long)conf_b.count, (unsigned long)problems);
        last = conf_b.count;
        problems_at_end = problems;
    }
    kfree(text);
    KCHECK(!bad);
    KCHECK_EQ(last, conf_a.count);              /* the whole text: every rule */
    KCHECK_EQ(conf_b.cap_count, conf_a.cap_count);
    KCHECK_EQ(problems_at_end, 0);

    /* The same with "off, pings on" written: a prefix may say "on" (the
     * line not there yet) - never anything not written. */
    conf_a.enabled = false;
    conf_a.ping = true;
    text = kmalloc(FIREWALL_STORE_MAX);
    KCHECK(text != NULL);
    n = firewall_format(text, FIREWALL_STORE_MAX, &conf_a);
    for (size_t cut = 0; cut <= n && !bad; cut++) {
        firewall_parse(text, cut, &conf_b, NULL);
        for (size_t i = 0; i < conf_b.count; i++)
            bad |= !rule_in(&conf_b.rules[i], conf_a.rules, conf_a.count);
    }
    kfree(text);
    KCHECK(!bad);
}

KTEST(firewall_conf_keeps_256_of_the_longest_rules)
{
    /* "allow out udp 65000-65535 to 192.168.200.100/24 app <32 letters>
     * profile public": as long as rules get (the file has no timed ones). */
    memset(&conf_a, 0, sizeof conf_a);
    for (size_t i = 0; i < NET_FW_RULES2_MAX; i++) {
        struct net_fw_rule2 *r = &conf_a.rules[i];
        r->action = NET_FW_ALLOW;
        r->direction = NET_FW_OUT;
        r->protocol = NET_FW_PROTO_UDP;
        r->port_first = (uint16_t)(65000 + i);
        r->port_last = 65535;
        r->prefix = 24;
        r->peer = 0xC0A8C800u;                  /* 192.168.200.0 */
        r->profiles = NET_FW_PROFILE_PUBLIC;
        r->subject_kind = NET_FW_SUBJECT_APP;
        memset(r->subject, 'a', NET_FW_APP_NAME_MAX - 3);
        ksnprintf(r->subject + NET_FW_APP_NAME_MAX - 3, 4, "%03lu", (unsigned long)i);
    }
    conf_a.count = NET_FW_RULES2_MAX;
    conf_a.enabled = true;
    conf_a.network_count = NET_FW_NETWORKS_MAX;
    for (size_t i = 0; i < NET_FW_NETWORKS_MAX; i++) {
        struct net_fw_network *nw = &conf_a.networks[i];
        memset(nw, 0, sizeof *nw);
        nw->gateway_mac[0] = 0x52;
        nw->gateway_mac[5] = (uint8_t)(i + 1);
        nw->ssid_len = 32;
        memset(nw->ssid, i % 2 ? '"' : '\n', 32); /* any bytes */
        nw->flags = NET_FW_NETWORK_WIRELESS;
        nw->profile = NET_FW_PROFILE_HOME;
    }
    /* Every app's cap, as long as they get: 32-letter names, the largest
     * number (K412). */
    conf_a.cap_count = NETLOG_CAPS_MAX;
    for (size_t i = 0; i < NETLOG_CAPS_MAX; i++) {
        struct netlog_cap *c = &conf_a.caps[i];
        memset(c, 0, sizeof *c);
        memset(c->app, 'c', 29);
        ksnprintf(c->app + 29, 4, "%03lu", (unsigned long)i);
        c->bytes = UINT64_MAX - i;
    }
    char *text = kmalloc(FIREWALL_STORE_MAX);
    KCHECK(text != NULL);
    size_t n = firewall_format(text, FIREWALL_STORE_MAX, &conf_a);
    bool fits = n < FIREWALL_STORE_MAX;
    /* No line longer than the settings format's 1,024 bytes. */
    size_t longest = 0, line = 0;
    for (size_t i = 0; i < n; i++) {
        line = text[i] == '\n' ? 0 : line + 1;
        if (line > longest)
            longest = line;
    }
    conf_b.enabled = false;
    conf_b.ping = true;
    struct firewall_parse_info info;
    size_t problems = firewall_parse(text, n, &conf_b, &info);
    kfree(text);
    KCHECK(fits);
    KCHECK(longest <= 1024);
    KCHECK_EQ(problems, 0);
    KCHECK(!info.migrated);
    KCHECK(conf_b.enabled && !conf_b.ping);
    KCHECK_EQ(conf_b.count, NET_FW_RULES2_MAX);
    KCHECK(same_rules(conf_b.rules, conf_a.rules, NET_FW_RULES2_MAX));
    KCHECK_EQ(conf_b.network_count, NET_FW_NETWORKS_MAX);
    KCHECK_EQ(memcmp(conf_b.networks, conf_a.networks, sizeof conf_a.networks), 0);
    KCHECK_EQ(conf_b.cap_count, NETLOG_CAPS_MAX);
    KCHECK_EQ(memcmp(conf_b.caps, conf_a.caps, sizeof conf_a.caps), 0);
}

KTEST(firewall_conf_reads_a_g7_file_as_home_rules)
{
    /* A file G7 wrote: no version, "allow" lines (one of them long, as
     * the oldest builds wrote it), an unknown key (G7's leniency). */
    char *old = kmalloc(8192);
    KCHECK(old != NULL);
    size_t o = (size_t)ksnprintf(old, 8192, "[firewall]\nenabled = true\nping = true\n"
                                 "colour = blue\nallow = [");
    for (size_t i = 0; i < NET_FW_RULES_MAX; i++)
        o += (size_t)ksnprintf(old + o, 8192 - o, "%s\"udp %lu-65535 from 192.168.200.0/24\"",
                               i ? ", " : "", (unsigned long)(65000 + i));
    o += (size_t)ksnprintf(old + o, 8192 - o, "]\nallow = [\"tcp 22\"]\n");
    struct firewall_parse_info info;
    conf_b.enabled = false;
    conf_b.ping = false;
    size_t problems = firewall_parse(old, o, &conf_b, &info);
    kfree(old);
    KCHECK(o > 2048);
    KCHECK_EQ(problems, 0);
    KCHECK(info.migrated);
    KCHECK(conf_b.enabled && conf_b.ping);
    KCHECK_EQ(conf_b.count, NET_FW_RULES_MAX + 1);
    struct net_fw_rule2 want;
    KCHECK(net_fw_rule2_parse("allow in tcp 22 profile home", &want));
    KCHECK(net_fw_rule2_same(&conf_b.rules[NET_FW_RULES_MAX], &want));
    KCHECK(net_fw_rule2_parse("allow in udp 65000-65535 from 192.168.200.0/24 profile home",
                              &want));
    KCHECK(net_fw_rule2_same(&conf_b.rules[0], &want));
    /* Written again, it is a file of today's version that reads back the
     * same. */
    char *text = kmalloc(FIREWALL_STORE_MAX);
    KCHECK(text != NULL);
    size_t n = firewall_format(text, FIREWALL_STORE_MAX, &conf_b);
    problems = firewall_parse(text, n, &conf_a, &info);
    kfree(text);
    KCHECK_EQ(problems, 0);
    KCHECK(!info.migrated);
    KCHECK_EQ(conf_a.count, conf_b.count);
    KCHECK(same_rules(conf_a.rules, conf_b.rules, conf_b.count));
}

/* ------------------------------------------- each app's cap (K412) -- */

static int read_text(const char *text, struct firewall_saved *out);

/* `text` parsed into conf_b: its problems; *rule_problems, *outdated. */
static size_t parse_caps(const char *text, size_t *rule_problems, bool *outdated)
{
    struct firewall_parse_info info;
    memset(&conf_b, 0, sizeof conf_b);
    size_t problems = firewall_parse(text, strlen(text), &conf_b, &info);
    *rule_problems = info.rule_problems;
    *outdated = info.outdated;
    return problems;
}

KTEST(firewall_conf_keeps_each_apps_cap)
{
    /* Written and read back exactly: the system's cap, an app's, the
     * largest number there is. */
    memset(&conf_a, 0, sizeof conf_a);
    conf_a.enabled = true;
    conf_a.cap_count = 3;
    strlcpy(conf_a.caps[0].app, NET_APP_SYSTEM_NAME, sizeof conf_a.caps[0].app);
    conf_a.caps[0].bytes = NET_APP_CAP_MIN;
    strlcpy(conf_a.caps[1].app, "mail", sizeof conf_a.caps[1].app);
    conf_a.caps[1].bytes = 50000000;
    strlcpy(conf_a.caps[2].app, "big_app-2", sizeof conf_a.caps[2].app);
    conf_a.caps[2].bytes = UINT64_MAX;
    char *text = kmalloc(FIREWALL_STORE_MAX);
    KCHECK(text != NULL);
    if (text == NULL)
        return;
    size_t n = firewall_format(text, FIREWALL_STORE_MAX, &conf_a);
    KCHECK(n < FIREWALL_STORE_MAX);
    KCHECK(strstr(text, "caps = 3\n") != NULL);
    KCHECK(strstr(text, "cap = [\"(system) 4096\", \"mail 50000000\", "
                        "\"big_app-2 18446744073709551615\"]\n") != NULL);
    size_t rule_problems = 9;
    bool outdated = true;
    KCHECK_EQ(parse_caps(text, &rule_problems, &outdated), 0);
    KCHECK(!outdated);
    KCHECK_EQ(conf_b.cap_count, 3);
    KCHECK_EQ(memcmp(conf_b.caps, conf_a.caps, 3 * sizeof conf_a.caps[0]), 0);
    kfree(text);

    /* A version 2 file (G7b: no caps): clean, and to be written again. */
    KCHECK_EQ(parse_caps("[firewall]\nversion = 2\nenabled = true\nrules = 0\nrule = []\n",
                         &rule_problems, &outdated), 0);
    KCHECK(outdated);
    KCHECK_EQ(conf_b.cap_count, 0);
    /* Version 3 must say how many caps it holds. */
    KCHECK_EQ(parse_caps("[firewall]\nversion = 3\nrules = 0\n", &rule_problems, &outdated),
              1);
    KCHECK_EQ(rule_problems, 0);
    KCHECK(!outdated);
    /* Damaged entries: below the least cap, a name no app has, a leading
     * zero, past 64 bits, no number, an app twice. Each a problem, the
     * good ones kept - but no rule's problem (no strict for them). */
    KCHECK_EQ(parse_caps("[firewall]\nversion = 3\ncaps = 7\nrules = 0\n"
                         "cap = [\"a 4095\", \"Mail 5000\", \"b 05000\", "
                         "\"c 18446744073709551616\", \"d\", \"e 5000\", \"e 6000\"]\n",
                         &rule_problems, &outdated), 7);       /* six entries, the count */
    KCHECK_EQ(rule_problems, 0);
    KCHECK_EQ(conf_b.cap_count, 1);
    KCHECK_EQ(strcmp(conf_b.caps[0].app, "e"), 0);
    KCHECK_EQ(conf_b.caps[0].bytes, 5000u);
    /* A line lost: the count says so. A count of more than there can be. */
    KCHECK_EQ(parse_caps("[firewall]\nversion = 3\ncaps = 2\nrules = 0\ncap = [\"e 5000\"]\n",
                         &rule_problems, &outdated), 1);
    KCHECK_EQ(parse_caps("[firewall]\nversion = 3\ncaps = 66\nrules = 0\n",
                         &rule_problems, &outdated), 1);
    /* More entries than apps there can be: the rest are problems. */
    char *many = kmalloc(8192);
    KCHECK(many != NULL);
    if (many == NULL)
        return;
    size_t m = (size_t)ksnprintf(many, 8192, "[firewall]\nversion = 3\ncaps = %u\nrules = 0\n",
                                 (unsigned)NETLOG_CAPS_MAX);
    for (size_t i = 0; i < NETLOG_CAPS_MAX + 2; i++)
        m += (size_t)ksnprintf(many + m, 8192 - m, "cap = [\"app%lu 5000\"]\n",
                               (unsigned long)i);
    KCHECK(m < 8192);
    KCHECK_EQ(parse_caps(many, &rule_problems, &outdated), 2);
    KCHECK_EQ(conf_b.cap_count, NETLOG_CAPS_MAX);
    kfree(many);

    /* Read through the store: damaged caps fail safe as any damage does
     * (on, no pings), without making apps strict. */
    struct firewall_saved *got = kmalloc(sizeof *got);
    KCHECK(got != NULL);
    if (got == NULL)
        return;
    int err = read_text("[firewall]\nversion = 3\nenabled = false\nping = true\n"
                        "strict = false\ncaps = 1\nrules = 0\nrule = []\n"
                        "cap = [\"mail 12\"]\n", got);
    KCHECK_EQ(err, 0);
    KCHECK_EQ(got->problems, 2);
    KCHECK(got->conf.enabled && !got->conf.ping && !got->conf.strict && got->forced);
    KCHECK_EQ(got->conf.cap_count, 0);
    kfree(got);
    vfs_unlink(RAM_CONF);
}

/* ------------------------------------------------ the checksum (K404) -- */

KTEST(firewall_conf_checksum_tells_bit_rot_from_the_file_written)
{
    memset(&conf_a, 0, sizeof conf_a);
    conf_a.enabled = true;
    conf_a.count = make_rules(conf_a.rules, 12, 1);
    KCHECK(net_fw_rule2_parse("allow in tcp 22 profile home", &conf_a.rules[conf_a.count]));
    conf_a.count++;
    conf_a.cap_count = 1;
    strlcpy(conf_a.caps[0].app, "mail", sizeof conf_a.caps[0].app);
    conf_a.caps[0].bytes = 50000000;
    char *text = kmalloc(FIREWALL_STORE_MAX);
    char *copy = kmalloc(FIREWALL_STORE_MAX);
    KCHECK(text != NULL && copy != NULL);
    if (text == NULL || copy == NULL) {
        kfree(text);
        kfree(copy);
        return;
    }
    size_t n = firewall_format(text, FIREWALL_STORE_MAX, &conf_a);
    KCHECK(n < FIREWALL_STORE_MAX);
    const char *line = strstr(text, "\nchecksum = sha256 ");
    KCHECK(line != NULL);
    /* The last line, 64 hex digits; the whole reads clean. */
    KCHECK(line != NULL && (size_t)(line - text) + 1 + 18 + 64 + 1 == n);
    struct firewall_parse_info info;
    KCHECK_EQ(firewall_parse(text, n, &conf_b, &info), 0);
    KCHECK_EQ(info.rule_problems, 0);

    /* One bit flipped, at every byte (bit i % 8 of byte i): always damage
     * that may have cost a rule. */
    size_t missed = 0;
    for (size_t i = 0; i < n; i++) {
        memcpy(copy, text, n);
        copy[i] = (char)(copy[i] ^ (1u << (i % 8)));
        size_t problems = firewall_parse(copy, n, &conf_b, &info);
        if (problems == 0 || info.rule_problems == 0) {
            if (missed++ < 4)
                kprintf("\n      bit %lu of byte %lu flipped: not seen", (unsigned long)(i % 8),
                        (unsigned long)i);
        }
    }
    KCHECK_EQ(missed, 0);

    /* Bit rot that still reads as a rule: "tcp 22" turned "tcp 23". The
     * rule is there - but the file is known to be damaged, and read
     * through the store it fails safe: on, no pings, strict. */
    memcpy(copy, text, n + 1);
    char *port = strstr(copy, "allow in tcp 22 profile home");
    KCHECK(port != NULL);
    if (port != NULL)
        port[14] = '3';
    KCHECK_EQ(firewall_parse(copy, n, &conf_b, &info), 1);
    KCHECK_EQ(info.rule_problems, 1);
    struct firewall_saved *got = kmalloc(sizeof *got);
    KCHECK(got != NULL);
    if (got != NULL) {
        KCHECK_EQ(read_text(copy, got), 0);
        KCHECK_EQ(got->problems, 1);
        KCHECK(got->conf.enabled && !got->conf.ping && got->conf.strict && got->forced);
    }

    /* Version 4 without its checksum (the line gone: a cut file). */
    memcpy(copy, text, n + 1);
    copy[line - text + 1] = '\0';
    KCHECK_EQ(firewall_parse(copy, strlen(copy), &conf_b, &info), 1);
    KCHECK_EQ(info.rule_problems, 1);
    /* Text after it, which it does not cover. */
    memcpy(copy, text, n + 1);
    strlcpy(copy + n, "rule = [\"allow in tcp 80 profile all\"]\n", FIREWALL_STORE_MAX - n);
    KCHECK(firewall_parse(copy, strlen(copy), &conf_b, &info) >= 1);
    KCHECK(info.rule_problems >= 1);
    /* Twice. */
    memcpy(copy, text, n + 1);
    strlcpy(copy + n, line + 1, FIREWALL_STORE_MAX - n);
    KCHECK(firewall_parse(copy, strlen(copy), &conf_b, &info) >= 1);
    KCHECK(info.rule_problems >= 1);
    /* Damaged values: too short, upper-case hex, another method. */
    static const char *const bad[] = { "checksum = sha256 00\n",
                                       "checksum = sha256 " "ABCDEF0123456789ABCDEF0123456789"
                                       "ABCDEF0123456789ABCDEF0123456789\n",
                                       "checksum = md5 0123456789abcdef0123456789abcdef\n" };
    for (size_t k = 0; k < sizeof bad / sizeof bad[0]; k++) {
        memcpy(copy, text, (size_t)(line - text) + 1);
        strlcpy(copy + (line - text) + 1, bad[k], FIREWALL_STORE_MAX - (size_t)(line - text) - 1);
        KCHECK_EQ(firewall_parse(copy, strlen(copy), &conf_b, &info), 1);
        KCHECK_EQ(info.rule_problems, 1);
    }

    /* Older files have none and read clean (and are to be written
     * again); a version 3 file with a checksum line has it checked. */
    static const char v3[] = "[firewall]\nversion = 3\ncaps = 0\nrules = 0\nrule = []\n";
    KCHECK_EQ(firewall_parse(v3, sizeof v3 - 1, &conf_b, &info), 0);
    KCHECK(info.outdated);
    memcpy(copy, v3, sizeof v3);
    strlcpy(copy + sizeof v3 - 1, line + 1, FIREWALL_STORE_MAX - sizeof v3);
    KCHECK_EQ(firewall_parse(copy, strlen(copy), &conf_b, &info), 1);    /* another file's */
    KCHECK_EQ(info.rule_problems, 1);
    kfree(got);
    kfree(copy);
    kfree(text);
    vfs_unlink(RAM_CONF);
}

/* The app's cap in the file: none (0) or its bytes; -1 no file to read. */
static int64_t cap_in_file(const char *app)
{
    struct firewall_saved *got = kmalloc(sizeof *got);
    if (got == NULL)
        return -1;
    int64_t result = -1;
    if (firewall_store_read(FIREWALL_STORE_PATH, got) == 0) {
        result = 0;
        for (size_t i = 0; i < got->conf.cap_count; i++)
            if (strcmp(got->conf.caps[i].app, app) == 0)
                result = (int64_t)got->conf.caps[i].bytes;
    }
    kfree(got);
    return result;
}

/* NET_APP_USAGE's cap for `app` now (0: none). */
static uint64_t cap_in_memory(const char *app)
{
    struct net_app_usage *list = kcalloc(NETLOG_APPS + 2, sizeof *list);
    if (list == NULL)
        return 0;
    size_t n = netlog_app_usage(list, NETLOG_APPS + 2);
    uint64_t cap = 0;
    for (size_t i = 0; i < n && i < NETLOG_APPS + 2; i++)
        if (strcmp(list[i].app, app) == 0)
            cap = list[i].cap_bytes;
    kfree(list);
    return cap;
}

KTEST(firewall_app_caps_are_kept_across_a_reload)
{
    /* As NET_APP_CAP: the cap in force, and written by the thread. */
    KCHECK_EQ(firewall_app_cap("ktcapkeep", 123456), 0);
    firewall_test_settle(5000);
    KCHECK_EQ(cap_in_memory("ktcapkeep"), 123456u);
    KCHECK_EQ(cap_in_file("ktcapkeep"), 123456);
    /* Gone from memory alone (as after a restart: netlog's table starts
     * empty), then the file read again as at boot: it is back. */
    KCHECK_EQ(netlog_app_cap("ktcapkeep", 0), 0);
    KCHECK_EQ(cap_in_memory("ktcapkeep"), 0u);
    firewall_test_reload();
    bool back = false;
    for (uint32_t waited = 0; waited < 5000 && !back; waited += 10) {
        back = cap_in_memory("ktcapkeep") == 123456;
        if (!back)
            thread_sleep_ms(10);
    }
    KCHECK(back);
    firewall_test_settle(5000);
    /* Taken away: gone from the file too. A bad name or size changes
     * nothing. */
    KCHECK_EQ(firewall_app_cap("ktcapkeep", 0), 0);
    KCHECK_EQ(firewall_app_cap("Bad Name", 123456), -EINVAL);
    KCHECK_EQ(firewall_app_cap("ktcapkeep", NET_APP_CAP_MIN - 1), -EINVAL);
    firewall_test_settle(5000);
    KCHECK_EQ(cap_in_memory("ktcapkeep"), 0u);
    KCHECK_EQ(cap_in_file("ktcapkeep"), 0);
}

/*
 * K1079: shutdown. A change made just before it is kept, and once it has
 * begun the thread opens no file (the volumes are being unmounted: a
 * save half done kept /home's disk busy and lost the change). The cap
 * path is a change the thread saves in the background, as a rule is.
 */
KTEST(firewall_shutdown_keeps_the_last_change_and_then_writes_nothing)
{
    firewall_test_settle(5000);
    KCHECK_EQ(firewall_app_cap("ktshutcap", 222222), 0);   /* the thread is kicked */
    firewall_shutdown(FIREWALL_SHUTDOWN_MS);
    bool stopped = false, working = true;
    firewall_test_file_work(&stopped, &working);
    KCHECK(stopped && !working);
    KCHECK_EQ(cap_in_file("ktshutcap"), 222222);           /* kept, by one or the other */
    /* After it: a change waits in memory, the thread doesn't write it,
     * however long it is given. */
    KCHECK_EQ(firewall_app_cap("ktshutcap", 333333), 0);
    thread_sleep_ms(300);
    firewall_test_file_work(&stopped, &working);
    KCHECK(stopped && !working);
    KCHECK_EQ(cap_in_file("ktshutcap"), 222222);
    /* A shutdown with the thread already out of file work writes what is
     * unsaved itself. */
    firewall_shutdown(FIREWALL_SHUTDOWN_MS);
    KCHECK_EQ(cap_in_file("ktshutcap"), 333333);
    /* Back to normal for the tests after this one. */
    firewall_test_resume();
    KCHECK_EQ(firewall_app_cap("ktshutcap", 0), 0);
    firewall_test_settle(5000);
    firewall_test_file_work(&stopped, &working);
    KCHECK(!stopped);
    KCHECK_EQ(cap_in_file("ktshutcap"), 0);
}

KTEST(firewall_rule_text_reads_back_what_it_writes)
{
    static const char *const good[][2] = {
        { "allow tcp 80", "allow in tcp 80 profile home" },
        { "allow in tcp 22 from 192.168.1.7/24", "allow in tcp 22 from 192.168.1.0/24 profile home" },
        { "allow out tcp 443 to 1.2.3.0/24 app mail", "allow out tcp 443 to 1.2.3.0/24 app mail profile all" },
        { "block both with 10.0.0.5", "block both with 10.0.0.5 profile all" },
        { "block with 10.0.0.0/8 profile public", "block both with 10.0.0.0/8 profile public" },
        { "block in udp", "block in udp profile all" },
        { "block out any app game", "block out app game profile all" },
        { "allow in tcp 8080 app httpd for 30m", "allow in tcp 8080 app httpd profile home for 30m" },
        { "allow in udp 5000-5010 profile all for 90s", "allow in udp 5000-5010 profile all for 90s" },
        { "allow in tcp 1-65535 for 2h", "allow in tcp profile home for 2h" },
        { "block in tcp 22 for 7d", "block in tcp 22 profile all for 7d" },
        { "allow in any from 192.168.1.5 profile all", "allow in any from 192.168.1.5 profile all" },
    };
    bool ok = true;
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        struct net_fw_rule2 r, back;
        char text[NET_FW_RULE2_TEXT_MAX];
        bool parsed = net_fw_rule2_parse(good[i][0], &r);
        if (parsed)
            net_fw_rule2_format(&r, text, sizeof text);
        bool same = parsed && strcmp(text, good[i][1]) == 0 &&
                    net_fw_rule2_parse(text, &back) && net_fw_rule2_same(&r, &back) &&
                    r.duration_s == back.duration_s;
        if (!same)
            kprintf("\n      \"%s\" -> \"%s\"", good[i][0], parsed ? text : "(refused)");
        ok &= same;
    }
    KCHECK(ok);
    static const char *const bad[] = {
        "", "allow", "deny tcp 80", "allow both tcp 80",     /* allow both: no */
        "allow out tcp 443",                                  /* out needs an app */
        "allow in tcp 0", "allow in tcp 80-79", "allow in tcp 65536",
        "allow in any 80", "allow in tcp 80 to 1.2.3.4",      /* `to` is for out */
        "block both from 1.2.3.4", "allow in tcp 80 from 1.2.3.4/33",
        "allow in tcp 80 app Mail", "allow in tcp 80 app -x",
        "allow in tcp 80 app aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", /* 33 letters */
        "allow in tcp 80 profile office", "allow in tcp 80 for 0m",
        "allow in tcp 80 for 8d", "allow in tcp 80 for 5", "allow in tcp 80 for 5w",
        "allow in tcp 80 profile home app x",                 /* order */
        "allow in tcp 80 extra", "block both with 1.2.3.4 1.2.3.5",
        "allow in from 1.2.3.4",                              /* no protocol */
        "block in any with 1.2.3.4",                          /* `with` is for both */
    };
    bool refused = true;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        struct net_fw_rule2 r;
        if (net_fw_rule2_parse(bad[i], &r)) {
            kprintf("\n      \"%s\" was taken", bad[i]);
            refused = false;
        }
    }
    KCHECK(refused);
}

/* ------------------------------------------- reading the file, failing -- */

static int write_text_all(const char *path, const char *text)
{
    return write_text(path, text, strlen(text));
}

static int read_text(const char *text, struct firewall_saved *out)
{
    int err = write_text_all(RAM_CONF, text);
    return err < 0 ? err : firewall_store_read(RAM_CONF, out);
}

KTEST(firewall_store_read_fails_safe)
{
    struct firewall_saved *got = kmalloc(sizeof *got);
    KCHECK(got != NULL);
    int err;

    /* A G7 file, damaged: "off" and "pings" are not believed; the valid
     * rules stay (Home only); its allow rules can't be an app's, so apps
     * are not made strict. */
    err = read_text("[firewall]\nenabled = false\nping = true\n"
                    "allow = [\"tcp 80\", \"bogus\", \"udp 53\"]\n", got);
    bool damaged_ok = err == 0 && got->problems == 1 && got->conf.enabled && !got->conf.ping &&
                      !got->conf.strict && got->forced && got->conf.count == 2 &&
                      got->conf.rules[0].port_first == 80 && got->migrated &&
                      got->conf.rules[0].profiles == NET_FW_PROFILE_HOME;
    /* Cut in the middle of a rule: that rule is lost, not widened. */
    err = read_text("[firewall]\nenabled = true\nallow = [\"tcp 22\", \"tcp 23 from 10.1", got);
    bool cut_ok = err == 0 && got->problems == 1 && got->conf.enabled &&
                  got->conf.count == 1 && got->conf.rules[0].port_first == 22 &&
                  got->conf.rules[0].prefix == 0;
    /* A key twice: which one did root mean? Neither "off" is taken. */
    err = read_text("[firewall]\nenabled = true\nenabled = false\nallow = []\n", got);
    bool twice_ok = err == 0 && got->problems == 1 && got->conf.enabled;
    /* Root's own clean "off" (with its rules) is root's choice. */
    err = read_text("[firewall]\nversion = 2\nenabled = false\nping = true\nstrict = false\n"
                    "rules = 1\nrule = [\"allow in tcp 80 profile all\"]\nnetwork = []\n", got);
    bool off_ok = err == 0 && got->problems == 0 && !got->conf.enabled && got->conf.ping &&
                  !got->forced && got->conf.count == 1 && !got->migrated;
    /* An empty file (damage that left nothing): on, no rules, strict. */
    err = read_text("", got);
    bool empty_ok = err == 0 && got->conf.enabled && !got->conf.ping && got->conf.count == 0 &&
                    got->conf.strict && got->problems == 1;
    /* Version 2, a rule entry damaged: it may have been an app's last
     * outgoing allow rule - strict, so no app gets out without one. */
    err = read_text("[firewall]\nversion = 2\nstrict = false\nrules = 2\n"
                    "rule = [\"allow out tcp 443 app mail profile all\", \"allow out tc\"]\n",
                    got);
    bool strict_ok = err == 0 && got->problems == 2 && got->conf.strict && got->forced &&
                     got->conf.count == 1;
    /* Version 2, every entry whole but a line gone (the count says 2): a
     * rule was lost - strict. */
    err = read_text("[firewall]\nversion = 2\nrules = 2\n"
                    "rule = [\"block both with 10.0.0.5 profile all\"]\n", got);
    bool count_ok = err == 0 && got->problems == 1 && got->conf.strict && got->conf.count == 1;
    /* Version 2, a `rule` key damaged into another word: not ignored. */
    err = read_text("[firewall]\nversion = 2\nrules = 1\n"
                    "rulf = [\"block both with 10.0.0.5 profile all\"]\n", got);
    bool key_ok = err == 0 && got->problems == 2 && got->conf.strict && got->conf.count == 0;
    /* A version from the future: damage, as far as this kernel can tell. */
    err = read_text("[firewall]\nversion = 9\nrules = 0\n", got);
    bool future_ok = err == 0 && got->problems == 1 && got->conf.strict;
    /* A timed rule is never written: in the file it is damage. */
    err = read_text("[firewall]\nversion = 2\nrules = 1\n"
                    "rule = [\"allow in tcp 80 profile home for 30m\"]\n", got);
    bool timed_ok = err == 0 && got->problems >= 1 && got->conf.count == 0;
    /* Networks: a damaged entry is skipped (a network forgotten is
     * Public: narrower), others stay; no strict for that alone. */
    err = read_text("[firewall]\nversion = 2\nrules = 0\nrule = []\n"
                    "network = [\"home 525400123456 4b6f76\", \"home 52540012\", "
                    "\"home 000000000000\", \"office 525400123457\"]\n", got);
    bool networks_ok = err == 0 && got->problems == 3 && !got->conf.strict &&
                       got->conf.network_count == 1 && got->conf.networks[0].ssid_len == 3 &&
                       got->conf.networks[0].gateway_mac[5] == 0x56;
    kfree(got);
    vfs_unlink(RAM_CONF);
    KCHECK(damaged_ok);
    KCHECK(cut_ok);
    KCHECK(twice_ok);
    KCHECK(off_ok);
    KCHECK(empty_ok);
    KCHECK(strict_ok);
    KCHECK(count_ok);
    KCHECK(key_ok);
    KCHECK(future_ok);
    KCHECK(timed_ok);
    KCHECK(networks_ok);
}

KTEST(firewall_store_read_finishes_or_undoes_a_cut_save)
{
    struct firewall_saved *got = kmalloc(sizeof *got);
    KCHECK(got != NULL);
    static const char good[] = "[firewall]\nenabled = true\nallow = [\"tcp 80\"]\n";
    static const char junk[] = "[firewall]\nenabled = false\nallow = [\"tcp 1-65535\"";
    /* The file and a .new a cut save left: the file counts, .new goes. */
    KCHECK_EQ(write_text(RAM_CONF, good, sizeof good - 1), 0);
    KCHECK_EQ(write_text(RAM_CONF ".new", junk, sizeof junk - 1), 0);
    int err = firewall_store_read(RAM_CONF, got);
    bool new_gone = !exists(RAM_CONF ".new");
    bool file_ok = err == 0 && got->problems == 0 && got->conf.enabled &&
                   got->conf.count == 1 && got->conf.rules[0].port_first == 80 &&
                   got->conf.rules[0].port_last == 80;
    /* Only a .new (the first save, cut before its rename): it may be
     * half written - not believed, deleted; no file. */
    vfs_unlink(RAM_CONF);
    KCHECK_EQ(write_text(RAM_CONF ".new", junk, sizeof junk - 1), 0);
    int lone_new = firewall_store_read(RAM_CONF, got);
    bool lone_gone = !exists(RAM_CONF ".new");
    /* An older build's swap cut between its two renames: .old is put back. */
    KCHECK_EQ(write_text(RAM_CONF ".old", good, sizeof good - 1), 0);
    int from_old = firewall_store_read(RAM_CONF, got);
    bool old_ok = from_old == 0 && got->conf.count == 1 && !exists(RAM_CONF ".old");
    /* A file too big to be firewall.conf: an error, and the caller keeps
     * the firewall as it is (store_load). */
    size_t big_size = FIREWALL_STORE_MAX + 1024;
    char *big = kmalloc(big_size);
    KCHECK(big != NULL);
    memset(big, '#', big_size);
    KCHECK_EQ(write_text(RAM_CONF, big, big_size), 0);
    kfree(big);
    int too_big = firewall_store_read(RAM_CONF, got);
    kfree(got);
    vfs_unlink(RAM_CONF);
    vfs_unlink(RAM_CONF ".new");
    vfs_unlink(RAM_CONF ".old");
    KCHECK_EQ(err, 0);
    KCHECK(new_gone);
    KCHECK(file_ok);
    KCHECK_EQ(lone_new, -ENOENT);
    KCHECK(lone_gone);
    KCHECK(old_ok);
    KCHECK_EQ(too_big, -EFBIG);
}

/* ------------------------------------------------------ power cuts -- */

#define OLD_RULES 20
#define NEW_RULES 40

static struct firewall_conf old_conf, new_conf;
#define old_rules old_conf.rules
#define new_rules new_conf.rules

/* What the file on the volume says: 0 the old state, 1 the new one, 2 no
 * file, -1 anything else (printed). */
static int judge(struct firewall_saved *got, bool first_save, const char *when)
{
    int err = firewall_store_read(CONF, got);
    if (err == -ENOENT && first_save)
        return 2;
    if (err == 0 && !first_save && same_state(got, true, false, old_rules, OLD_RULES))
        return 0;
    if (err == 0 && same_state(got, true, true, new_rules, NEW_RULES))
        return 1;
    kprintf("\n      %s: read %s, %lu rules, %lu problems, enabled %d, ping %d", when,
            error_name(err), (unsigned long)got->conf.count, (unsigned long)got->problems,
            got->conf.enabled, got->conf.ping);
    return -1;
}

static void cuts(struct ktest_context *ktest_ctx, struct ktest_volume *v, bool first_save,
                 struct firewall_saved *got)
{
    static const char *const mode_names[] = { "dropped", "failing" };
    const char *fs = ktest_fs_name(v->kind);
    for (int mode = POWERCUT_DROP; mode <= POWERCUT_FAIL; mode++) {
        unsigned seen[3] = { 0 };
        uint64_t cut = 0;
        for (; cut < MAX_CUTS; cut++) {
            char when[96];
            ksnprintf(when, sizeof when, "%s, %s save, writes %s after %lu", fs,
                      first_save ? "first" : "a", mode_names[mode], (unsigned long)cut);
            powercut_arm_writes(cut, (enum powercut_mode)mode);
            int result = ktest_volume_mount(v);
            if (result == 0)
                result = firewall_store_write(CONF, &new_conf);
            bool lost = powercut_dropped();
            /* A disk that failed: the rules read back from it as it is
             * now, read-only, before anything is repaired. */
            if (result == 0 || mode == POWERCUT_FAIL) {
                int now = v->mounted ? judge(got, first_save, when) : 2;
                KCHECK(now >= 0);
            }
            ktest_volume_unmount(v);
            lost |= powercut_dropped();
            if (!lost && result < 0)
                kprintf("\n      %s: the uncut save failed: %s", when, error_name(result));
            KCHECK(lost || result == 0);

            KCHECK_EQ(ktest_volume_reboot(v), 0);
            struct ktest_fsck check;
            int err = ktest_volume_fsck(v, true, &check);
            if (err < 0 || check.left > 0)
                kprintf("\n      %s: the check %s (%s)", when,
                        err < 0 ? error_name(err) : "left problems", check.what);
            KCHECK_EQ(err, 0);
            KCHECK_EQ(check.left, 0);
            KCHECK_EQ(ktest_volume_mount(v), 0);
            int state = judge(got, first_save, when);
            KCHECK_EQ(ktest_volume_unmount(v), 0);
            KCHECK(state >= 0);
            /* A run that lost no write holds the new rules. */
            if (!lost && state != 1)
                kprintf("\n      %s: nothing lost, but the file isn't the new one", when);
            KCHECK(lost || state == 1);
            seen[state]++;
            KCHECK_EQ(ktest_volume_rewind(v), 0);
            if (!lost)
                break;
        }
        KCHECK(cut < MAX_CUTS);
        kprintf("\n      %s %s save, writes %s: %lu cuts: old %u, new %u, none %u", fs,
                first_save ? "first" : "a", mode_names[mode], (unsigned long)cut + 1,
                seen[0], seen[1], seen[2]);
    }
}

static void power_cuts(struct ktest_context *ktest_ctx, enum ktest_fs kind)
{
    memset(&old_conf, 0, sizeof old_conf);
    memset(&new_conf, 0, sizeof new_conf);
    old_conf.count = make_rules(old_rules, OLD_RULES, 1);
    new_conf.count = make_rules(new_rules, NEW_RULES, 2);
    old_conf.enabled = new_conf.enabled = new_conf.ping = true;
    struct firewall_saved *got = kmalloc(sizeof *got);
    KCHECK(got != NULL);
    bool set_up = true;
    for (int first_save = 0; first_save <= 1 && set_up && !ktest_ctx->failed; first_save++) {
        struct ktest_volume v;
        uint64_t sectors = kind == KTEST_FS_FAT32 ? FAT_SECTORS : SMALL_SECTORS;
        int err = ktest_volume_make(&v, kind, "ktfw", sectors, MOUNT);
        if (err < 0) {
            kfree(got);
            KCHECK_EQ(err, 0);
        }
        err = ktest_volume_mount(&v);
        if (err == 0 && !first_save)
            err = firewall_store_write(CONF, &old_conf);
        int unmount = ktest_volume_unmount(&v);
        if (err == 0 && unmount == 0) {
            powercut_mark();
            cuts(ktest_ctx, &v, first_save, got);
        }
        powercut_arm_writes(UINT64_MAX, POWERCUT_DROP);
        ktest_volume_drop(&v);
        if (err != 0 || unmount != 0) {
            kprintf("\n      %s: setting up: %s, %s", ktest_fs_name(kind), error_name(err),
                    error_name(unmount));
            set_up = false;
        }
    }
    kfree(got);
    vfs_rmdir(MOUNT);
    KCHECK(set_up);
}

KTEST(firewall_save_survives_power_cuts_fat32) { power_cuts(ktest_ctx, KTEST_FS_FAT32); }
KTEST(firewall_save_survives_power_cuts_exfat) { power_cuts(ktest_ctx, KTEST_FS_EXFAT); }
KTEST(firewall_save_survives_power_cuts_ext4)  { power_cuts(ktest_ctx, KTEST_FS_EXT4); }

/* ---------------------------------------------- the thread's sleep (K425) -- */

/* Wait up to `ms` for the firewall thread to sleep with no deadline. */
static bool thread_goes_idle(uint32_t ms, uint64_t *wakes)
{
    bool idle = false;
    for (uint32_t waited = 0; waited <= ms; waited += 20) {
        firewall_test_thread(wakes, &idle);
        if (idle)
            return true;
        thread_sleep_ms(20);
    }
    return false;
}

/* With nothing to do the thread sleeps with no deadline (it woke every
 * FIREWALL_RETRY_MS, 5 s, before K425), and a change of the mounts - /home
 * may have moved - wakes it, once, after which it sleeps again. */
KTEST(firewall_thread_sleeps_until_there_is_work)
{
    firewall_test_settle(5000);
    uint64_t before = 0, after = 0, woken = 0;
    bool idle = thread_goes_idle(10000, &before);
    if (!idle) {
        struct net_fw_status st;
        firewall_get_status(&st);
        kprintf("\n      the firewall thread keeps a deadline (store: %s)", st.store);
    }
    KCHECK(idle);
    /* Longer than the old period: not a single wake-up. */
    thread_sleep_ms(FIREWALL_RETRY_MS + 2000);
    firewall_test_thread(&after, &idle);
    if (after != before)
        kprintf("\n      it woke %lu times while idle", (unsigned long)(after - before));
    KCHECK_EQ(after - before, 0);
    KCHECK(idle);
    /* What block_changed's hook does (vfs_mount, vfs_bind, unmounts). */
    block_changed();
    bool idle_again = false;
    for (uint32_t waited = 0; waited <= 2000; waited += 10) {
        firewall_test_thread(&woken, &idle_again);
        if (woken > after)
            break;
        thread_sleep_ms(10);
    }
    KCHECK(woken > after);
    /* ...and goes back to its sleep with no deadline. */
    uint64_t settled = 0;
    KCHECK(thread_goes_idle(5000, &settled));
    KCHECK(settled - after <= 2);       /* the kick, and perhaps another change's */
}

/* ---------------------------------------- the last good copy (K419) -- */

KTEST(firewall_restore_blocks_gives_back_only_block_rules)
{
    static const char *const good_rules[] = {
        "block both with 10.123.4.5 profile all", "allow in tcp 22 profile all",
        "block out tcp 25 app mail profile all", "block in udp 5000-5010 profile public",
    };
    memset(&conf_a, 0, sizeof conf_a);
    memset(&conf_b, 0, sizeof conf_b);
    for (size_t i = 0; i < 4; i++)
        KCHECK(net_fw_rule2_parse(good_rules[i], &conf_a.rules[conf_a.count++]));
    /* What a damaged file kept: one of the blocks, and an allow of its own. */
    KCHECK(net_fw_rule2_parse("block in udp 5000-5010 profile public", &conf_b.rules[0]));
    KCHECK(net_fw_rule2_parse("allow in tcp 80 profile all", &conf_b.rules[1]));
    conf_b.count = 2;
    size_t no_room = 99;
    KCHECK_EQ(firewall_restore_blocks(&conf_b, &conf_a, &no_room), 2u);
    KCHECK_EQ(no_room, 0u);
    KCHECK_EQ(conf_b.count, 4u);
    KCHECK(rule_in(&conf_a.rules[0], conf_b.rules, conf_b.count));
    KCHECK(rule_in(&conf_a.rules[2], conf_b.rules, conf_b.count));
    KCHECK(!rule_in(&conf_a.rules[1], conf_b.rules, conf_b.count));    /* allow: never */
    /* Again: nothing twice. */
    KCHECK_EQ(firewall_restore_blocks(&conf_b, &conf_a, NULL), 0u);
    /* A full table: what does not fit is counted, never written past. */
    conf_b.count = make_rules(conf_b.rules, NET_FW_RULES2_MAX, 1);
    KCHECK_EQ(conf_b.count, (size_t)NET_FW_RULES2_MAX);
    KCHECK_EQ(firewall_restore_blocks(&conf_b, &conf_a, &no_room), 0u);
    KCHECK_EQ(no_room, 3u);
    KCHECK_EQ(conf_b.count, (size_t)NET_FW_RULES2_MAX);
}

#define GOOD_BLOCK "block both with 10.123.4.5 profile all"
#define HAND_RULE  "allow in tcp 9 profile home"     /* what a hand edit put there */

/* Is GOOD_BLOCK among the rules in force? */
static bool good_block_in_force(void)
{
    struct net_fw_rule2 want;
    if (!net_fw_rule2_parse(GOOD_BLOCK, &want))
        return false;
    static struct net_fw_rule2 now[NET_FW_RULES2_MAX];
    size_t n = firewall_get_rules2(now, NET_FW_RULES2_MAX);
    for (size_t i = 0; i < n && i < NET_FW_RULES2_MAX; i++)
        if (net_fw_rule2_same(&now[i], &want))
            return true;
    return false;
}

/* The id of the rule in force that `text` says, or 0. */
static uint32_t rule_id_of(const char *text)
{
    struct net_fw_rule2 want;
    if (!net_fw_rule2_parse(text, &want))
        return 0;
    static struct net_fw_rule2 now[NET_FW_RULES2_MAX];
    size_t n = firewall_get_rules2(now, NET_FW_RULES2_MAX);
    for (size_t i = 0; i < n && i < NET_FW_RULES2_MAX; i++)
        if (net_fw_rule2_same(&now[i], &want))
            return now[i].id;
    return 0;
}

/* Replace `from` with `to` in the file at `path` (first place), and save
 * it whole - a hand edit, or damage on the disk. */
static bool edit_file(const char *path, const char *from, const char *to)
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(path, FIREWALL_STORE_MAX, &data, &size) < 0)
        return false;
    char *text = kmalloc(size + 1 + strlen(to));
    bool ok = text != NULL;
    if (ok) {
        memcpy(text, data, size);
        text[size] = '\0';
        char *at = strstr(text, from);
        ok = at != NULL;
        if (ok) {
            size_t tail = strlen(at + strlen(from));
            memmove(at + strlen(to), at + strlen(from), tail + 1);
            memcpy(at, to, strlen(to));
            ok = vfs_save_atomic(path, text, strlen(text),
                                 FILE_MODE_OWNER_R | FILE_MODE_OWNER_W) == 0;
        }
    }
    kfree(text);
    kfree(data);
    return ok;
}

/* Read the file again as at boot and wait for the thread to finish. */
static void reload(void)
{
    firewall_test_reload();
    for (uint32_t waited = 0; waited < 5000; waited += 10) {
        struct net_fw_status st;
        firewall_get_status(&st);
        if (st.flags & NET_FW_LOADED)
            break;
        thread_sleep_ms(10);
    }
    firewall_test_settle(5000);
}

/* K511: as reload, as a boot would (what only memory held forgotten). */
static void reboot(void)
{
    firewall_test_reboot();
    for (uint32_t waited = 0; waited < 5000; waited += 10) {
        struct net_fw_status st;
        firewall_get_status(&st);
        if (st.flags & NET_FW_LOADED)
            break;
        thread_sleep_ms(10);
    }
    firewall_test_settle(5000);
}

static uint32_t fw_flags(void)
{
    struct net_fw_status st;
    firewall_get_status(&st);
    return st.flags;
}

static void restore_body(struct ktest_context *ktest_ctx)
{
    /* Saved: firewall.conf and its last good copy, both with the rule. */
    struct net_fw_rule2 r;
    KCHECK(net_fw_rule2_parse(GOOD_BLOCK, &r));
    KCHECK(firewall_rule_add(&r, true) > 0);
    firewall_test_settle(5000);
    struct firewall_saved *got = kmalloc(sizeof *got);
    KCHECK(got != NULL);
    if (got == NULL)
        return;
    KCHECK_EQ(firewall_store_read(FIREWALL_GOOD_PATH, got), 0);
    KCHECK_EQ(got->problems, 0u);
    KCHECK(rule_in(&r, got->conf.rules, got->conf.count));

    /* 1. The block rule's entry damaged on the disk: dropped by failing
     * safe - and given back from the copy; still the safe mode. */
    KCHECK(edit_file(FIREWALL_STORE_PATH, "with 10.123.4.5", "with 10.123.4.5.9"));
    reload();
    KCHECK(good_block_in_force());
    uint32_t flags = fw_flags();
    KCHECK(flags & NET_FW_FORCED);
    KCHECK(flags & NET_FW_RESTORED);
    KCHECK(flags & NET_FW_STRICT);
    /* The damaged file stays as it is until root changes something, and
     * the copy is never written from it. */
    KCHECK_EQ(firewall_store_read(FIREWALL_GOOD_PATH, got), 0);
    KCHECK_EQ(got->problems, 0u);

    /* 2. A hand edit deleting the rule (the owner, K404: damage too). */
    KCHECK(edit_file(FIREWALL_STORE_PATH, "\"block both with 10.123.4.5.9 profile all\"",
                     "\"" HAND_RULE "\""));
    reload();
    KCHECK(good_block_in_force());
    KCHECK(fw_flags() & NET_FW_RESTORED);

    /* 3. The copy damaged too: nothing to give back from; failing safe as
     * before (the rule lost, forced, strict). */
    KCHECK(edit_file(FIREWALL_GOOD_PATH, "with 10.123.4.5", "with 10.123.4.5.9"));
    reload();
    KCHECK(!good_block_in_force());
    flags = fw_flags();
    KCHECK(flags & NET_FW_FORCED);
    KCHECK(!(flags & NET_FW_RESTORED));
    KCHECK(flags & NET_FW_STRICT);

    /* Root's next change writes both whole again and ends the safe mode. */
    KCHECK_EQ(firewall_set(NET_FW_OPT_STRICT, false, true), 0);
    firewall_test_settle(5000);
    flags = fw_flags();
    KCHECK(!(flags & (NET_FW_FORCED | NET_FW_RESTORED | NET_FW_STRICT)));
    KCHECK_EQ(firewall_store_read(FIREWALL_STORE_PATH, got), 0);
    KCHECK_EQ(got->problems, 0u);
    KCHECK_EQ(firewall_store_read(FIREWALL_GOOD_PATH, got), 0);
    KCHECK_EQ(got->problems, 0u);
    kfree(got);
}

/*
 * K419 review: the file damaged and its last good copy unreadable (an
 * error, not missing): the copy may still hold the block the damage cost,
 * so no save writes over it - not root's next change either. Before, that
 * save rewrote the copy from the damaged rules and the block was gone for
 * good. K511: not only this boot - the mark on the disk carries it over a
 * reboot, and the first load that reads the copy gives its blocks back.
 */
static void keep_good_body(struct ktest_context *ktest_ctx)
{
    struct net_fw_rule2 r;
    KCHECK(net_fw_rule2_parse(GOOD_BLOCK, &r));
    KCHECK(firewall_rule_add(&r, true) > 0);
    firewall_test_settle(5000);
    struct firewall_saved *got = kmalloc(sizeof *got);
    KCHECK(got != NULL);
    if (got == NULL)
        return;
    KCHECK(edit_file(FIREWALL_STORE_PATH, "with 10.123.4.5", "with 10.123.4.5.9"));
    firewall_test_good_read_error(-EIO);
    reload();
    firewall_test_good_read_error(0);
    KCHECK(!good_block_in_force());             /* nothing given back */
    KCHECK(!(fw_flags() & NET_FW_RESTORED));
    /* Root changes something: firewall.conf is written whole, the copy is
     * left as it was - with the block. */
    KCHECK_EQ(firewall_set(NET_FW_OPT_STRICT, false, true), 0);
    firewall_test_settle(5000);
    KCHECK_EQ(firewall_store_read(FIREWALL_STORE_PATH, got), 0);
    KCHECK_EQ(got->problems, 0u);
    KCHECK(!rule_in(&r, got->conf.rules, got->conf.count));
    KCHECK_EQ(firewall_store_read(FIREWALL_GOOD_PATH, got), 0);
    KCHECK_EQ(got->problems, 0u);
    KCHECK(rule_in(&r, got->conf.rules, got->conf.count));
    /* K511: ... and the mark is on the disk, so a boot knows it too. */
    struct file_info info;
    KCHECK_EQ(vfs_stat(FIREWALL_KEEP_PATH, &info), 0);

    /* K511: a boot while the copy still can't be read: the (whole) file
     * holds no block, nothing is given back, and the copy and the mark
     * stay through root's next change. Before K511 the boot forgot, and
     * that save wrote the copy over: the block gone for good. */
    firewall_test_good_read_error(-EIO);
    reboot();
    firewall_test_good_read_error(0);
    KCHECK(!good_block_in_force());
    KCHECK_EQ(firewall_set(NET_FW_OPT_STRICT, true, true), 0);
    firewall_test_settle(5000);
    KCHECK_EQ(firewall_set(NET_FW_OPT_STRICT, false, true), 0);
    firewall_test_settle(5000);
    KCHECK_EQ(firewall_store_read(FIREWALL_GOOD_PATH, got), 0);
    KCHECK(rule_in(&r, got->conf.rules, got->conf.count));
    KCHECK_EQ(vfs_stat(FIREWALL_KEEP_PATH, &info), 0);

    /* K511: a boot that reads the copy: its block goes back in although
     * the file is whole, is saved in the file, and the mark goes. */
    reboot();
    KCHECK(good_block_in_force());
    KCHECK(fw_flags() & NET_FW_RESTORED);
    KCHECK(!(fw_flags() & NET_FW_FORCED));      /* (the file is whole) */
    KCHECK_EQ(firewall_store_read(FIREWALL_STORE_PATH, got), 0);
    KCHECK_EQ(got->problems, 0u);
    KCHECK(rule_in(&r, got->conf.rules, got->conf.count));
    KCHECK_EQ(vfs_stat(FIREWALL_KEEP_PATH, &info), -ENOENT);
    /* Only once: root's removal now holds over the next boot. */
    uint32_t id = rule_id_of(GOOD_BLOCK);
    KCHECK(id != 0);
    KCHECK_EQ(firewall_rule_remove(id), 0);
    firewall_test_settle(5000);
    reboot();
    KCHECK(!good_block_in_force());

    /* A damage after root's removal gives nothing back (the copy follows
     * root's rules again): put the block back, damage, and it returns. */
    KCHECK(firewall_rule_add(&r, true) > 0);
    firewall_test_settle(5000);
    KCHECK(edit_file(FIREWALL_STORE_PATH, "ping = false", "ping = maybe"));
    KCHECK(edit_file(FIREWALL_STORE_PATH, "with 10.123.4.5", "with 10.123.4.5.9"));
    reload();
    KCHECK(good_block_in_force());
    KCHECK(fw_flags() & NET_FW_RESTORED);
    /* ... and that load read the copy: saves write it again. */
    KCHECK_EQ(firewall_set(NET_FW_OPT_STRICT, false, true), 0);
    firewall_test_settle(5000);
    KCHECK_EQ(firewall_store_read(FIREWALL_GOOD_PATH, got), 0);
    KCHECK_EQ(got->problems, 0u);
    KCHECK_EQ(vfs_stat(FIREWALL_KEEP_PATH, &info), -ENOENT);
    kfree(got);
}

KTEST(firewall_an_unreadable_last_good_copy_is_never_written_over)
{
    firewall_test_settle(5000);
    uint32_t before = fw_flags();
    keep_good_body(ktest_ctx);
    firewall_test_good_read_error(0);
    reboot();                       /* (a mark a failed check left: taken off) */
    uint32_t id;
    while ((id = rule_id_of(GOOD_BLOCK)) != 0)
        if (firewall_rule_remove(id) != 0)
            break;
    firewall_set(NET_FW_OPT_STRICT, (before & NET_FW_STRICT) != 0, true);
    firewall_test_settle(5000);
}

KTEST(firewall_damaged_conf_gets_its_block_rules_back_from_the_last_good_copy)
{
    firewall_test_settle(5000);
    uint32_t before = fw_flags();
    restore_body(ktest_ctx);
    /* Put back: the test's rule gone, strict as it was. */
    static const char *const added[] = { GOOD_BLOCK, HAND_RULE };
    for (size_t i = 0; i < 2; i++) {
        uint32_t id;
        while ((id = rule_id_of(added[i])) != 0)
            if (firewall_rule_remove(id) != 0)
                break;
    }
    firewall_set(NET_FW_OPT_STRICT, (before & NET_FW_STRICT) != 0, true);
    firewall_test_settle(5000);
    KCHECK(!good_block_in_force());
    KCHECK(!(fw_flags() & NET_FW_FORCED));
}

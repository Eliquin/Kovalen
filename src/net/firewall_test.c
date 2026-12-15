/*
 * firewall_test.c - the firewall's rules on disk, under faults (G7).
 *
 * The rules in memory filter; firewall.conf only carries them across a
 * reboot. What these tests prove is the promise of firewall.c FAILING
 * SAFE: whatever happens to the file - cut short, damaged, a save cut by
 * a power failure at any write, a disk that turns read-only in the middle
 * of a save - the firewall read back from it is never more open than the
 * valid rules: the old rules or the new ones exactly, or fewer, never a
 * rule nobody wrote, never "off" or "pings on" from a damaged file.
 *
 *  firewall_conf_cut_short_anywhere_is_never_more_open
 *      the text the kernel writes, cut after every byte and parsed
 *  firewall_conf_keeps_64_of_the_longest_rules
 *      the old writer put every rule on one line, longer than the reader
 *      took (1,024 bytes): 30 or more long rules were all lost at the next
 *      boot. Now: 16 per line, and long lines of old files read again
 *  firewall_store_read_fails_safe
 *      on the RAM file system: a damaged file (forced on, no pings, the
 *      valid rules), a key twice, root's clean "off", the leftovers of a
 *      cut save (.new, .old), a file too big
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
 *      none, or the new one).
 */
#include "test/ktest.h"
#include "test/ktest_disk.h"
#include "net/firewall.h"
#include "fs/vfs.h"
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
 * common. Every fourth from a network (the longest text). */
static size_t make_rules(struct net_fw_rule *rules, size_t n, unsigned seed)
{
    memset(rules, 0, n * sizeof *rules);
    for (size_t i = 0; i < n; i++) {
        rules[i].protocol = i % 2 ? NET_FW_PROTO_UDP : NET_FW_PROTO_TCP;
        rules[i].port_first = (uint16_t)(1000 * seed + 10 * i);
        rules[i].port_last = (uint16_t)(rules[i].port_first + i % 3);
        if (i % 4 == 0) {
            rules[i].prefix = 24;
            rules[i].source = 0x0A000000u | (uint32_t)(seed << 16) | (uint32_t)(i << 8);
        }
    }
    return n;
}

static bool rule_in(const struct net_fw_rule *r, const struct net_fw_rule *set, size_t count)
{
    for (size_t i = 0; i < count; i++)
        if (memcmp(r, &set[i], sizeof *r) == 0)
            return true;
    return false;
}

/* Does `got` say exactly enabled/ping/rules? */
static bool same_state(const struct firewall_saved *got, bool enabled, bool ping,
                       const struct net_fw_rule *rules, size_t count)
{
    return got->problems == 0 && got->enabled == enabled && got->ping == ping &&
           got->count == count && memcmp(got->rules, rules, count * sizeof *rules) == 0;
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

KTEST(firewall_conf_cut_short_anywhere_is_never_more_open)
{
    static struct net_fw_rule rules[NET_FW_RULES_MAX], back[NET_FW_RULES_MAX];
    size_t count = make_rules(rules, 40, 1);
    char *text = kmalloc(16384);
    KCHECK(text != NULL);
    size_t n = firewall_format(text, 16384, true, false, rules, count);
    KCHECK(n < 16384);
    bool bad = false;
    size_t last = 0;
    for (size_t cut = 0; cut <= n && !bad; cut++) {
        bool enabled = true, ping = false;
        size_t got = 0;
        firewall_parse(text, cut, &enabled, &ping, back, NET_FW_RULES_MAX, &got);
        /* The text says "on, no pings": no prefix of it says otherwise,
         * and every rule read is one of the rules written. */
        bad = !enabled || ping || got > count;
        for (size_t i = 0; i < got && !bad; i++)
            bad = !rule_in(&back[i], rules, count);
        if (bad)
            kprintf("\n      cut at %lu: more open than the text", (unsigned long)cut);
        last = got;
    }
    kfree(text);
    KCHECK(!bad);
    KCHECK_EQ(last, count);                     /* the whole text: every rule */

    /* The same with "off, pings on" written: a prefix may say "on" (the
     * line not there yet) - never anything not written. */
    text = kmalloc(16384);
    KCHECK(text != NULL);
    n = firewall_format(text, 16384, false, true, rules, count);
    for (size_t cut = 0; cut <= n && !bad; cut++) {
        bool enabled = true, ping = false;
        size_t got = 0;
        firewall_parse(text, cut, &enabled, &ping, back, NET_FW_RULES_MAX, &got);
        for (size_t i = 0; i < got; i++)
            bad |= !rule_in(&back[i], rules, count);
    }
    kfree(text);
    KCHECK(!bad);
}

KTEST(firewall_conf_keeps_64_of_the_longest_rules)
{
    /* "udp 65000-65535 from 192.168.200.0/24": as long as rules get. */
    static struct net_fw_rule rules[NET_FW_RULES_MAX], back[NET_FW_RULES_MAX];
    memset(rules, 0, sizeof rules);
    for (size_t i = 0; i < NET_FW_RULES_MAX; i++) {
        rules[i].protocol = NET_FW_PROTO_UDP;
        rules[i].port_first = (uint16_t)(65000 + i);
        rules[i].port_last = 65535;
        rules[i].prefix = 24;
        rules[i].source = 0xC0A8C800u;          /* 192.168.200.0 */
    }
    char *text = kmalloc(16384);
    KCHECK(text != NULL);
    size_t n = firewall_format(text, 16384, true, false, rules, NET_FW_RULES_MAX);
    bool fits = n < 16384;
    /* No line longer than the settings format's 1,024 bytes. */
    size_t longest = 0, line = 0;
    for (size_t i = 0; i < n; i++) {
        line = text[i] == '\n' ? 0 : line + 1;
        if (line > longest)
            longest = line;
    }
    bool enabled = false, ping = true;
    size_t count = 0;
    size_t problems = firewall_parse(text, n, &enabled, &ping, back, NET_FW_RULES_MAX, &count);
    kfree(text);
    KCHECK(fits);
    KCHECK(longest <= 1024);
    KCHECK_EQ(problems, 0);
    KCHECK(enabled && !ping);
    KCHECK_EQ(count, NET_FW_RULES_MAX);
    KCHECK_EQ(memcmp(back, rules, sizeof rules), 0);

    /* A file an older build wrote: all 64 on one line of about 2,700
     * bytes. Read again now. */
    char *old = kmalloc(16384);
    KCHECK(old != NULL);
    size_t o = (size_t)ksnprintf(old, 16384, "[firewall]\nenabled = true\nping = false\nallow = [");
    for (size_t i = 0; i < NET_FW_RULES_MAX; i++) {
        char rule[NET_FW_RULE_TEXT_MAX];
        net_fw_rule_format(&rules[i], rule, sizeof rule);
        o += (size_t)ksnprintf(old + o, 16384 - o, "%s\"%s\"", i ? ", " : "", rule);
    }
    o += (size_t)ksnprintf(old + o, 16384 - o, "]\n");
    problems = firewall_parse(old, o, &enabled, &ping, back, NET_FW_RULES_MAX, &count);
    kfree(old);
    KCHECK(o > 2048);
    KCHECK_EQ(problems, 0);
    KCHECK_EQ(count, NET_FW_RULES_MAX);
}

/* ------------------------------------------- reading the file, failing -- */

static int read_text(const char *text, struct firewall_saved *out)
{
    int err = write_text(RAM_CONF, text, strlen(text));
    return err < 0 ? err : firewall_store_read(RAM_CONF, out);
}

KTEST(firewall_store_read_fails_safe)
{
    struct firewall_saved *got = kmalloc(sizeof *got);
    KCHECK(got != NULL);
    int err;

    /* Damaged: "off" and "pings" are not believed; the valid rule stays. */
    err = read_text("[firewall]\nenabled = false\nping = true\n"
                    "allow = [\"tcp 80\", \"bogus\", \"udp 53\"]\n", got);
    bool damaged_ok = err == 0 && got->problems == 1 && got->enabled && !got->ping &&
                      got->forced_on && got->count == 2 && got->rules[0].port_first == 80;
    /* Cut in the middle of a rule: that rule is lost, not widened. */
    err = read_text("[firewall]\nenabled = true\nallow = [\"tcp 22\", \"tcp 23 from 10.1", got);
    bool cut_ok = err == 0 && got->problems == 1 && got->enabled && got->count == 1 &&
                  got->rules[0].port_first == 22 && got->rules[0].prefix == 0;
    /* A key twice: which one did root mean? Neither "off" is taken. */
    err = read_text("[firewall]\nenabled = true\nenabled = false\n", got);
    bool twice_ok = err == 0 && got->problems == 1 && got->enabled;
    /* Root's own clean "off" (with its rules) is root's choice. */
    err = read_text("[firewall]\nenabled = false\nping = true\nallow = [\"tcp 80\"]\n", got);
    bool off_ok = err == 0 && got->problems == 0 && !got->enabled && got->ping &&
                  !got->forced_on && got->count == 1;
    /* An empty file (damage that left nothing): on, no rules. */
    err = read_text("", got);
    bool empty_ok = err == 0 && got->enabled && !got->ping && got->count == 0;
    kfree(got);
    vfs_unlink(RAM_CONF);
    KCHECK(damaged_ok);
    KCHECK(cut_ok);
    KCHECK(twice_ok);
    KCHECK(off_ok);
    KCHECK(empty_ok);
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
    bool file_ok = err == 0 && got->problems == 0 && got->enabled && got->count == 1 &&
                   got->rules[0].port_first == 80 && got->rules[0].port_last == 80;
    /* Only a .new (the first save, cut before its rename): it may be
     * half written - not believed, deleted; no file. */
    vfs_unlink(RAM_CONF);
    KCHECK_EQ(write_text(RAM_CONF ".new", junk, sizeof junk - 1), 0);
    int lone_new = firewall_store_read(RAM_CONF, got);
    bool lone_gone = !exists(RAM_CONF ".new");
    /* An older build's swap cut between its two renames: .old is put back. */
    KCHECK_EQ(write_text(RAM_CONF ".old", good, sizeof good - 1), 0);
    int from_old = firewall_store_read(RAM_CONF, got);
    bool old_ok = from_old == 0 && got->count == 1 && !exists(RAM_CONF ".old");
    /* A file too big to be firewall.conf: an error, and the caller keeps
     * the firewall as it is (store_load). */
    char *big = kmalloc(17 * 1024);
    KCHECK(big != NULL);
    memset(big, '#', 17 * 1024);
    KCHECK_EQ(write_text(RAM_CONF, big, 17 * 1024), 0);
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

static struct net_fw_rule old_rules[NET_FW_RULES_MAX], new_rules[NET_FW_RULES_MAX];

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
            error_name(err), (unsigned long)got->count, (unsigned long)got->problems,
            got->enabled, got->ping);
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
                result = firewall_store_write(CONF, true, true, new_rules, NEW_RULES);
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
    make_rules(old_rules, OLD_RULES, 1);
    make_rules(new_rules, NEW_RULES, 2);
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
            err = firewall_store_write(CONF, true, false, old_rules, OLD_RULES);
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

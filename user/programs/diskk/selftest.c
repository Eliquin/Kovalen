/*
 * selftest.c - `diskk --selftest`: the rules (every key, wrong values,
 * duplicates, unknown sections and keys, the two layers) and the
 * decisions, without a disk. Run by the KTEST diskk_passes_its_selftest.
 */
#include "diskk.h"

static int failures, checks;

#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                      \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)

static char last_problem[200];
static size_t problem_count;

static void record(void *context, const char *message)
{
    (void)context;
    strlcpy(last_problem, message, sizeof last_problem);
    problem_count++;
}

static struct diskk_rules rules;

static void read2(const char *defaults, const char *own)
{
    problem_count = 0;
    last_problem[0] = '\0';
    diskk_rules_read(&rules, defaults, defaults ? strlen(defaults) : 0, own,
                     own ? strlen(own) : 0, record, NULL);
}

static void read1(const char *own)
{
    read2(NULL, own);
}

static struct volume_device volume(const char *name, uint32_t serial, uint32_t flags)
{
    struct volume_device v;
    memset(&v, 0, sizeof v);
    strlcpy(v.name, name, sizeof v.name);
    strlcpy(v.kind, "FAT32", sizeof v.kind);
    v.serial = serial;
    v.flags = flags;
    v.plug = 1;
    return v;
}

static void serials(void)
{
    uint32_t s = 0;
    CHECK(diskk_serial_parse("1A2B-3C4D", &s) && s == 0x1A2B3C4D, "upper case");
    CHECK(diskk_serial_parse("1a2b-3c4d", &s) && s == 0x1A2B3C4D, "lower case");
    CHECK(!diskk_serial_parse("1A2B3C4D", &s), "no dash");
    CHECK(!diskk_serial_parse("1A2B-3C4", &s), "short");
    CHECK(!diskk_serial_parse("1A2B-3C4DE", &s), "long");
    CHECK(!diskk_serial_parse("1A2G-3C4D", &s), "not hex");
    CHECK(!diskk_serial_parse("", &s), "empty");
    char text[10];
    diskk_serial_format(0x00AB12CD, text);
    CHECK(strcmp(text, "00AB-12CD") == 0, "format: %s", text);
}

static void places(void)
{
    CHECK(diskk_place_allowed("/backup"), "/backup");
    CHECK(diskk_place_allowed("/Photos_2026-a"), "letters, digits, - and _");
    CHECK(!diskk_place_allowed("/disk") && !diskk_place_allowed("/disk12"), "the kernel's");
    CHECK(diskk_place_allowed("/disks") && diskk_place_allowed("/disk1a"), "only exactly");
    CHECK(!diskk_place_allowed("/Home") && !diskk_place_allowed("/bin"), "system folders");
    CHECK(!diskk_place_allowed("/a/b") && !diskk_place_allowed("backup") &&
          !diskk_place_allowed("/") && !diskk_place_allowed("/a b") &&
          !diskk_place_allowed("/.."), "not one plain name");
    CHECK(!diskk_place_allowed("/abcdefghijklmnopqrstuvwxyz0123456"), "33 characters");
}

static void reading(void)
{
    read1(NULL);
    CHECK(rules.count == 0 && rules.all_mount == DISKK_MOUNT_AUTO && !rules.all_read_only &&
          problem_count == 0, "nothing: mount everything, normally");

    read1("[all]\nmount = \"never\"\naccess = \"read-only\"\n\n"
          "[volume-1A2B-3C4D]\nname = \"backup stick\"\nplace = \"/backup\"\n"
          "access = \"read-only\"\nmount = \"auto\"\n\n"
          "[volume-0000-0001]\nmount = \"never\"\n");
    CHECK(problem_count == 0, "a correct file: %s", last_problem);
    CHECK(rules.all_mount == DISKK_MOUNT_NEVER && rules.all_read_only, "[all]");
    const struct diskk_rule *r = diskk_rule_for(&rules, 0x1A2B3C4D);
    CHECK(r != NULL && strcmp(r->place, "/backup") == 0 && r->read_only &&
          r->mount == DISKK_MOUNT_AUTO && strcmp(r->name, "backup stick") == 0, "the rule");
    r = diskk_rule_for(&rules, 1);
    CHECK(r != NULL && r->mount == DISKK_MOUNT_NEVER && r->place[0] == '\0' && !r->read_only,
          "never");
    CHECK(diskk_rule_for(&rules, 0) == NULL && diskk_rule_for(&rules, 2) == NULL, "no rule");

    /* A mistake leaves its section out whole, never half of it. */
    read1("[volume-1A2B-3C4D]\nplace = \"/backup\"\naccess = \"readonly\"\n");
    CHECK(diskk_rule_for(&rules, 0x1A2B3C4D) == NULL && problem_count == 1,
          "a wrong word: the rule is left out (%s)", last_problem);
    read1("[volume-1A2B-3C4D]\nplace = \"/bin\"\n");
    CHECK(diskk_rule_for(&rules, 0x1A2B3C4D) == NULL && strstr(last_problem, "/bin") != NULL,
          "a system folder");
    read1("[volume-1A2B-3C4D]\nplace = \"/disk3\"\n");
    CHECK(diskk_rule_for(&rules, 0x1A2B3C4D) == NULL, "/diskN");
    read1("[volume-1A2B-3C4D]\nplace = \"/x\"\ncolour = \"red\"\n");
    CHECK(diskk_rule_for(&rules, 0x1A2B3C4D) == NULL && strstr(last_problem, "colour") != NULL,
          "an unknown key");
    read1("[volume-1A2B-3C4D]\nplace = 5\n");
    CHECK(diskk_rule_for(&rules, 0x1A2B3C4D) == NULL, "a number, not a string");
    read1("[volume-1A2B]\nplace = \"/x\"\n[volume-0000-0000]\nplace = \"/y\"\n[disks]\na = \"b\"\n");
    CHECK(rules.count == 0 && problem_count == 3, "bad section names: %zu", problem_count);
    read1("[all]\nmount = \"sometimes\"\n");
    CHECK(rules.all_mount == DISKK_MOUNT_AUTO && problem_count == 1, "a wrong [all]");
    read1("mount = \"never\"\n[all]\n");
    CHECK(rules.all_mount == DISKK_MOUNT_AUTO && problem_count == 1, "a key outside sections");
    read1("[volume-1A2B-3C4D\nplace = \"/x\"\n");
    CHECK(problem_count >= 1 && rules.count == 0, "a broken line");

    /* The same key twice: the last counts (the settings format's rule). */
    read1("[volume-1A2B-3C4D]\nplace = \"/one\"\nplace = \"/two\"\n");
    r = diskk_rule_for(&rules, 0x1A2B3C4D);
    CHECK(r != NULL && strcmp(r->place, "/two") == 0, "the last one counts");

    /* Root's rule for a volume replaces the defaults' one whole. */
    read2("[all]\nmount = \"never\"\n[volume-1A2B-3C4D]\nplace = \"/a\"\naccess = \"read-only\"\n",
          "[all]\naccess = \"read-only\"\n[volume-1A2B-3C4D]\nplace = \"/b\"\n");
    r = diskk_rule_for(&rules, 0x1A2B3C4D);
    CHECK(r != NULL && strcmp(r->place, "/b") == 0 && !r->read_only && rules.count == 1,
          "root's rule replaces the default one");
    CHECK(rules.all_mount == DISKK_MOUNT_NEVER && rules.all_read_only,
          "[all]: root's keys over the defaults'");

    /* Many rules: the first DISKK_RULES_MAX count. */
    static char many[DISKK_RULES_MAX * 48 + 100];
    size_t n = 0;
    for (int i = 1; i <= DISKK_RULES_MAX + 2; i++)
        n += (size_t)snprintf(many + n, sizeof many - n, "[volume-0000-%04X]\nmount = \"never\"\n",
                              i);
    read1(many);
    CHECK(rules.count == DISKK_RULES_MAX && problem_count == 2, "too many rules");
    /* Long text and a long line are no harm. */
    static char junk[DISK_SVC_RULES_MAX];
    memset(junk, 'x', sizeof junk - 1);
    junk[sizeof junk - 1] = '\0';
    read1(junk);
    CHECK(rules.count == 0, "junk");
}

static void deciding(void)
{
    read1("[volume-1A2B-3C4D]\nplace = \"/backup\"\naccess = \"read-only\"\n"
          "[volume-0000-0001]\nmount = \"never\"\n");
    struct diskk_decision d;
    struct volume_device v = volume("usb0p1", 0x1A2B3C4D, VOLUME_REMOVABLE);
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_MOUNT && strcmp(d.place, "/backup") == 0 && d.read_only &&
          d.rule != NULL, "a rule");
    v = volume("usb1", 0x0BAD0BAD, VOLUME_REMOVABLE);
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_MOUNT && d.place[0] == '\0' && !d.read_only && d.rule == NULL,
          "no rule: the next /diskN");
    v = volume("usb1", 1, 0);
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_SKIP_RULE, "never");
    v = volume("usb0p1", 0x1A2B3C4D, VOLUME_MOUNTED);
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_LEAVE, "mounted");
    v = volume("usb0p1", 0x1A2B3C4D, VOLUME_EJECTED);
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_LEAVE, "ejected: only a person mounts it again");
    v = volume("nvme0p3", 0, 0);
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_MOUNT && d.rule == NULL, "no serial: never a rule");

    read1("[all]\nmount = \"never\"\n[volume-1A2B-3C4D]\nplace = \"/backup\"\n");
    v = volume("usb1", 0x0BAD0BAD, 0);
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_SKIP_RULE, "[all] never");
    /* Audit 16 M2: a serial is forgeable, so a rule never gives what
     * [all] withholds - a crafted stick with the backup stick's serial
     * waits like any other. */
    v = volume("usb0p1", 0x1A2B3C4D, 0);
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_SKIP_RULE && !d.by_rule, "a rule can't mount past [all] never");
    read1("[all]\nmount = \"never\"\n[volume-1A2B-3C4D]\nmount = \"auto\"\n");
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_SKIP_RULE, "not even one that says auto");
    read1("[all]\naccess = \"read-only\"\n");
    v = volume("usb1", 7, 0);
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_MOUNT && d.read_only, "[all] read-only");
    read1("[all]\naccess = \"read-only\"\n[volume-1A2B-3C4D]\nplace = \"/backup\"\n");
    v = volume("usb0p1", 0x1A2B3C4D, 0);
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_MOUNT && d.read_only && strcmp(d.place, "/backup") == 0,
          "a rule without access stays read-only under [all] read-only");
    read1("[all]\naccess = \"read-only\"\n[volume-1A2B-3C4D]\naccess = \"normal\"\n");
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_MOUNT && d.read_only, "nor one that says normal");
    read1("[volume-1A2B-3C4D]\nmount = \"never\"\n");
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_SKIP_RULE && d.by_rule, "a rule may take rights away");
}

/* K1436: the kernel's identity as text, and rules bound to it. */
static struct disk_svc_identity usb_answer(uint16_t vendor, uint16_t product, const char *ascii)
{
    struct disk_svc_identity in;
    memset(&in, 0, sizeof in);
    in.flags = DISK_SVC_IDENTITY_USB;
    in.usb_vendor = vendor;
    in.usb_product = product;
    for (size_t i = 0; ascii[i] != '\0'; i++)
        in.serial[2 * i] = (uint8_t)ascii[i];
    in.serial_length = (uint32_t)(2 * strlen(ascii));
    return in;
}

static void identities(void)
{
    struct diskk_identity id, other;
    struct disk_svc_identity in = usb_answer(0x0781, 0x5567, "4C530001230911116025");
    CHECK(diskk_identity_from(&in, &id) && id.usb_vendor == 0x0781 &&
          id.usb_product == 0x5567 && strcmp(id.usb_serial, "4C530001230911116025") == 0,
          "a plain serial as its text");
    /* Not plain (a non-ASCII unit, a ':', an odd length): the bytes in
     * hex, so an ASCII serial "hex:e900" can't pass for U+00E9. */
    in = usb_answer(1, 2, "A");
    in.serial[0] = 0xE9;
    CHECK(diskk_identity_from(&in, &id) && strcmp(id.usb_serial, "hex:e900") == 0,
          "non-ASCII: hex, got %s", id.usb_serial);
    in = usb_answer(1, 2, "hex:e900");
    CHECK(diskk_identity_from(&in, &other) && strcmp(other.usb_serial, id.usb_serial) != 0 &&
          strcmp(other.usb_serial, "hex:6800650078003a006500390030003000") == 0,
          "a plain serial starting hex: is hex too: no collision (%s)", other.usb_serial);
    in = usb_answer(1, 2, "1-0000:00:06.0-1");
    CHECK(diskk_identity_from(&in, &other) && strcmp(other.usb_serial, "1-0000:00:06.0-1") == 0,
          "a ':' inside is plain");
    in = usb_answer(1, 2, "AB");
    in.serial_length = 3;
    CHECK(diskk_identity_from(&in, &id) && strcmp(id.usb_serial, "hex:410042") == 0,
          "an odd length: hex");
    in = usb_answer(1, 2, "AB");
    in.flags = 0;
    CHECK(!diskk_identity_from(&in, &id), "not USB: no identity");
    in = usb_answer(1, 2, "");
    CHECK(!diskk_identity_from(&in, &id), "no serial: no identity");
    in = usb_answer(1, 2, "AB");
    in.serial_length = DISK_SVC_IDENTITY_SERIAL_MAX + 2;
    CHECK(!diskk_identity_from(&in, &id), "a length past the field: refused");
    in = usb_answer(1, 2, "AB");
    memset(in.serial, 0xFF, sizeof in.serial);
    in.serial_length = DISK_SVC_IDENTITY_SERIAL_MAX;
    CHECK(diskk_identity_from(&in, &id) &&
          strlen(id.usb_serial) == 4 + 2 * DISK_SVC_IDENTITY_SERIAL_MAX, "the longest: fits");

    /* Reading: all three or the section is left out; forms checked. */
    const char *bound = "[all]\nmount = \"never\"\naccess = \"read-only\"\n"
                        "[volume-1A2B-3C4D]\nplace = \"/backup\"\nusb_vendor = \"0781\"\n"
                        "usb_product = \"5567\"\nusb_serial = \"4C530001230911116025\"\n";
    read1(bound);
    CHECK(rules.count == 1 && rules.rules[0].bound && problem_count == 0 &&
          rules.rules[0].identity.usb_vendor == 0x0781, "a bound rule: %s", last_problem);
    read1("[volume-1A2B-3C4D]\nusb_vendor = \"0781\"\nusb_product = \"5567\"\n");
    CHECK(rules.count == 0 && problem_count == 1, "part of an identity: left out");
    read1("[volume-1A2B-3C4D]\nusb_vendor = \"781\"\nusb_product = \"5567\"\n"
          "usb_serial = \"X\"\n");
    CHECK(rules.count == 0 && problem_count == 1, "three hex digits: left out");
    read1("[volume-1A2B-3C4D]\nusb_vendor = \"0781\"\nusb_product = \"5567\"\n"
          "usb_serial = \"hex:e9\"\n");
    CHECK(rules.count == 1, "a hex serial");
    read1("[volume-1A2B-3C4D]\nusb_vendor = \"0781\"\nusb_product = \"5567\"\n"
          "usb_serial = \"hex:E9\"\n");
    CHECK(rules.count == 0, "upper-case hex could never match: left out");
    read1("[volume-1A2B-3C4D]\nusb_vendor = \"0781\"\nusb_product = \"5567\"\n"
          "usb_serial = \"a:b\"\n");
    CHECK(rules.count == 1, "a ':' in a plain serial");
    read1("[volume-1A2B-3C4D]\nusb_vendor = \"0781\"\nusb_product = \"5567\"\n"
          "usb_serial = \"hex:xyz\"\n");
    CHECK(rules.count == 0, "hex: with no hex after it: left out");
    read1("[volume-1A2B-3C4D]\nusb_vendor = \"0781\"\nusb_product = \"5567\"\n"
          "usb_serial = \"a b\"\n");
    CHECK(rules.count == 0, "a space could never match: left out");
    read1("[volume-1A2B-3C4D]\nusb_vendor = \"0781\"\nusb_product = \"5567\"\n"
          "usb_serial = 5\n");
    CHECK(rules.count == 0, "not a string: left out");

    /* Deciding: on its disk it admits past [all] what it says (and only
     * that: what it leaves out is [all]'s - review of K1430, L2);
     * anywhere else it is not applied - a copied serial gets nothing. */
    read1(bound);
    struct diskk_decision d;
    struct volume_device v = volume("usb0p1", 0x1A2B3C4D, VOLUME_REMOVABLE);
    in = usb_answer(0x0781, 0x5567, "4C530001230911116025");
    diskk_identity_from(&in, &id);
    diskk_decide(&rules, &v, &id, &d);
    CHECK(d.action == DISKK_SKIP_RULE && d.bound && !d.by_rule,
          "its disk, a rule with only a place: [all]'s never holds");
    read1("[all]\nmount = \"never\"\naccess = \"read-only\"\n"
          "[volume-1A2B-3C4D]\nplace = \"/backup\"\nmount = \"auto\"\nusb_vendor = \"0781\"\n"
          "usb_product = \"5567\"\nusb_serial = \"4C530001230911116025\"\n");
    diskk_decide(&rules, &v, &id, &d);
    CHECK(d.action == DISKK_MOUNT && d.bound && d.read_only &&
          strcmp(d.place, "/backup") == 0, "its disk, mount auto only: mounted at its place, "
          "[all]'s read-only holds");
    read1("[all]\nmount = \"never\"\naccess = \"read-only\"\n"
          "[volume-1A2B-3C4D]\nplace = \"/backup\"\nmount = \"auto\"\naccess = \"normal\"\n"
          "usb_vendor = \"0781\"\nusb_product = \"5567\"\n"
          "usb_serial = \"4C530001230911116025\"\n");
    diskk_decide(&rules, &v, &id, &d);
    CHECK(d.action == DISKK_MOUNT && d.bound && !d.read_only &&
          strcmp(d.place, "/backup") == 0, "its disk, said: mounted, writable, at its place");
    in = usb_answer(0x0781, 0x5567, "4C530001230911116026");
    diskk_identity_from(&in, &other);
    diskk_decide(&rules, &v, &other, &d);
    CHECK(d.action == DISKK_SKIP_RULE && d.other_disk && d.rule == NULL && !d.bound,
          "another serial: [all] never holds");
    in = usb_answer(0x0782, 0x5567, "4C530001230911116025");
    diskk_identity_from(&in, &other);
    diskk_decide(&rules, &v, &other, &d);
    CHECK(d.action == DISKK_SKIP_RULE && d.other_disk, "another vendor");
    in = usb_answer(0x0781, 0x5568, "4C530001230911116025");
    diskk_identity_from(&in, &other);
    diskk_decide(&rules, &v, &other, &d);
    CHECK(d.action == DISKK_SKIP_RULE && d.other_disk, "another product");
    diskk_decide(&rules, &v, NULL, &d);
    CHECK(d.action == DISKK_SKIP_RULE && d.other_disk, "no identity at all");
    read1("[all]\naccess = \"read-only\"\n[volume-1A2B-3C4D]\nusb_vendor = \"0781\"\n"
          "usb_product = \"5567\"\nusb_serial = \"4C530001230911116025\"\n");
    diskk_decide(&rules, &v, &id, &d);
    CHECK(d.action == DISKK_MOUNT && d.read_only, "its disk, no access given: [all]'s read-only");
    read1("[all]\naccess = \"read-only\"\n[volume-1A2B-3C4D]\naccess = \"normal\"\n"
          "usb_vendor = \"0781\"\n"
          "usb_product = \"5567\"\nusb_serial = \"4C530001230911116025\"\n");
    diskk_decide(&rules, &v, &id, &d);
    CHECK(d.action == DISKK_MOUNT && !d.read_only, "its disk: writable past [all]");
    diskk_decide(&rules, &v, &other, &d);
    CHECK(d.action == DISKK_MOUNT && d.read_only && d.place[0] == '\0',
          "another disk: [all] read-only, no place");
    read1("[volume-1A2B-3C4D]\nmount = \"never\"\nusb_vendor = \"0781\"\n"
          "usb_product = \"5567\"\nusb_serial = \"4C530001230911116025\"\n");
    diskk_decide(&rules, &v, &id, &d);
    CHECK(d.action == DISKK_SKIP_RULE && d.by_rule && d.bound, "its disk: never");
}

/* Audit 16 L4: a passing refusal is tried again, a bounded number of
 * times; a lasting one never. */
static void retrying(void)
{
    CHECK(diskk_mount_again(-ENOMEM, 1), "no memory now: again");
    CHECK(diskk_mount_again(-EBUSY, 1) && diskk_mount_again(-EINTR, 1) &&
          diskk_mount_again(-EAGAIN, 1), "busy, interrupted: again");
    CHECK(diskk_mount_again(-ENOMEM, DISKK_MOUNT_TRIES - 1), "up to the last try");
    CHECK(!diskk_mount_again(-ENOMEM, DISKK_MOUNT_TRIES), "then given up on");
    CHECK(!diskk_mount_again(-EINVAL, 1) && !diskk_mount_again(-ESTALE, 1) &&
          !diskk_mount_again(-EACCES, 1) && !diskk_mount_again(-EIO, 1) &&
          !diskk_mount_again(0, 1), "a lasting refusal: never again");
}

int diskk_selftest(void)
{
    retrying();
    serials();
    places();
    reading();
    deciding();
    identities();
    if (failures == 0)
        printf("diskk self-test: all %d checks passed\n", checks);
    else
        printf("diskk self-test: %d of %d checks FAILED\n", failures, checks);
    return failures == 0 ? 0 : 1;
}

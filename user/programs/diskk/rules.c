/*
 * rules.c - diskk's rules and decisions (diskk.h). No system calls: the
 * selftest runs every case without a disk.
 */
#include "diskk.h"
#include "lib/settings_internal.h"

#define SECTION_PREFIX "volume-"

bool diskk_serial_parse(const char *text, uint32_t *out)
{
    uint32_t v = 0;
    for (int i = 0; i < 9; i++) {
        char c = text[i];
        if (i == 4) {
            if (c != '-')
                return false;
            continue;
        }
        int d = c >= '0' && c <= '9' ? c - '0'
              : c >= 'a' && c <= 'f' ? c - 'a' + 10
              : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0)
            return false;
        v = v << 4 | (uint32_t)d;
    }
    if (text[9] != '\0')
        return false;
    *out = v;
    return true;
}

void diskk_serial_format(uint32_t serial, char out[10])
{
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 0, shift = 28; i < 9; i++) {
        if (i == 4) {
            out[i] = '-';
            continue;
        }
        out[i] = hex[(serial >> shift) & 0xF];
        shift -= 4;
    }
    out[9] = '\0';
}

bool diskk_place_allowed(const char *place)
{
    static const char *const system_folders[] = {
        "bin", "boot", "config", "dev", "etc", "home", "lib", "media", "mnt", "proc",
        "res", "root", "run", "sbin", "srv", "sys", "tmp", "usr", "var",
    };
    if (place[0] != '/')
        return false;
    size_t n = strlen(place + 1);
    if (n == 0 || n > 32)
        return false;
    for (const char *c = place + 1; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
              (*c >= '0' && *c <= '9') || *c == '-' || *c == '_'))
            return false;
    if (strncmp(place, "/disk", 5) == 0) {
        const char *c = place + 5;
        while (*c >= '0' && *c <= '9')
            c++;
        if (*c == '\0')
            return false;               /* /disk, /diskN: the kernel's names */
    }
    for (size_t i = 0; i < sizeof system_folders / sizeof system_folders[0]; i++) {
        const char *a = place + 1, *b = system_folders[i];
        while (*a && *b && (*a | 0x20) == *b)
            a++, b++;
        if (*a == '\0' && *b == '\0')
            return false;
    }
    return true;
}

/* ----------------------------------------------------------- identity -- */

static bool serial_char_plain(uint16_t unit)
{
    return unit >= 0x21 && unit <= 0x7E && unit != '"' && unit != '\\';
}

bool diskk_identity_from(const struct disk_svc_identity *in, struct diskk_identity *out)
{
    memset(out, 0, sizeof *out);
    uint32_t n = in->serial_length;
    if (!(in->flags & DISK_SVC_IDENTITY_USB) || n == 0 || n > sizeof in->serial)
        return false;
    out->usb_vendor = in->usb_vendor;
    out->usb_product = in->usb_product;
    bool plain = n % 2 == 0;
    for (uint32_t i = 0; plain && i < n; i += 2)
        plain = serial_char_plain((uint16_t)(in->serial[i] | in->serial[i + 1] << 8));
    /* A plain serial that itself starts "hex:" is written in hex too, so
     * the two forms never meet. */
    static const uint8_t hex_prefix[] = { 'h', 0, 'e', 0, 'x', 0, ':', 0 };
    if (plain && n >= sizeof hex_prefix && memcmp(in->serial, hex_prefix, sizeof hex_prefix) == 0)
        plain = false;
    if (plain) {
        for (uint32_t i = 0; i < n; i += 2)
            out->usb_serial[i / 2] = (char)in->serial[i];
        out->usb_serial[n / 2] = '\0';
        return true;
    }
    static const char hex[] = "0123456789abcdef";
    memcpy(out->usb_serial, "hex:", 4);
    for (uint32_t i = 0; i < n; i++) {
        out->usb_serial[4 + 2 * i] = hex[in->serial[i] >> 4];
        out->usb_serial[5 + 2 * i] = hex[in->serial[i] & 0xF];
    }
    out->usb_serial[4 + 2 * n] = '\0';
    return true;
}

/* "0781" -> 0x0781: exactly four hex digits. */
static bool usb_id_parse(const char *text, uint16_t *out)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char c = text[i];
        int d = c >= '0' && c <= '9' ? c - '0'
              : c >= 'a' && c <= 'f' ? c - 'a' + 10
              : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0)
            return false;
        v = v << 4 | (uint32_t)d;
    }
    if (text[4] != '\0')
        return false;
    *out = (uint16_t)v;
    return true;
}

/* A serial text as diskk_identity_from writes it: plain characters (not
 * starting "hex:"), or "hex:" and an even number (2 to 2 *
 * DISK_SVC_IDENTITY_SERIAL_MAX) of lower-case hex digits. Anything else
 * could never match. */
static bool usb_serial_text_ok(const char *text)
{
    size_t n = strlen(text);
    if (n == 0 || n >= DISKK_SERIAL_TEXT_MAX)
        return false;
    if (strncmp(text, "hex:", 4) == 0) {
        size_t digits = n - 4;
        if (digits == 0 || digits % 2 != 0 || digits > 2 * DISK_SVC_IDENTITY_SERIAL_MAX)
            return false;
        for (size_t i = 4; i < n; i++)
            if (!((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'a' && text[i] <= 'f')))
                return false;
        return true;
    }
    if (n > DISK_SVC_IDENTITY_SERIAL_MAX / 2)
        return false;
    for (size_t i = 0; i < n; i++)
        if (!serial_char_plain((unsigned char)text[i]))
            return false;
    return true;
}

static bool identity_equal(const struct diskk_identity *a, const struct diskk_identity *b)
{
    return a->usb_vendor == b->usb_vendor && a->usb_product == b->usb_product &&
           strcmp(a->usb_serial, b->usb_serial) == 0;
}

/* ------------------------------------------------------------ reading -- */

struct reader {
    struct diskk_rules *out;
    diskk_report_fn report;
    void *context;
    const char *file;                   /* "defaults" or "root's disks.conf"  */
};

static void say(struct reader *r, const char *format, ...)
{
    char line[200];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    r->out->problems++;
    if (r->report != NULL)
        r->report(r->context, line);
}

static void parse_problem(void *context, unsigned line, const char *message)
{
    struct reader *r = context;
    say(r, "%s, line %u: %s (the line is left out)", r->file, line, message);
}

/* A string value of the section, or NULL (missing); *bad on a non-string. */
static const char *string_of(const struct doc *d, const char *section, const char *key, bool *bad)
{
    const struct value *v = settings_doc_find(d, section, key);
    if (v == NULL)
        return NULL;
    if (v->type != SETTINGS_STRING) {
        *bad = true;
        return NULL;
    }
    return v->text;
}

static bool word_mount(const char *text, enum diskk_mount *out)
{
    if (strcmp(text, "auto") == 0)
        *out = DISKK_MOUNT_AUTO;
    else if (strcmp(text, "never") == 0)
        *out = DISKK_MOUNT_NEVER;
    else
        return false;
    return true;
}

static bool word_access(const char *text, bool *read_only)
{
    if (strcmp(text, "normal") == 0)
        *read_only = false;
    else if (strcmp(text, "read-only") == 0)
        *read_only = true;
    else
        return false;
    return true;
}

/* Every key of a section must be one of `allowed`. */
static bool keys_known(struct reader *r, const struct doc *d, const char *section,
                       const char *const *allowed)
{
    for (size_t i = 0; i < d->count; i++) {
        const struct line *l = &d->lines[i];
        if (l->kind != LINE_ENTRY || strcmp(l->section, section) != 0)
            continue;
        bool known = false;
        for (size_t k = 0; allowed[k] != NULL; k++)
            known |= strcmp(l->key, allowed[k]) == 0;
        if (!known) {
            say(r, "%s, line %u: [%s] has no key \"%s\" (the section is left out)", r->file,
                l->number, section, l->key);
            return false;
        }
    }
    return true;
}

static void read_all(struct reader *r, const struct doc *d)
{
    static const char *const keys[] = { "mount", "access", NULL };
    if (!keys_known(r, d, "all", keys))
        return;
    bool bad = false;
    const char *mount = string_of(d, "all", "mount", &bad);
    const char *access = string_of(d, "all", "access", &bad);
    enum diskk_mount m = r->out->all_mount;
    bool ro = r->out->all_read_only;
    if (bad || (mount != NULL && !word_mount(mount, &m)) ||
        (access != NULL && !word_access(access, &ro))) {
        say(r, "%s: [all] has a value that isn't one of its words (mount: \"auto\" or "
            "\"never\"; access: \"normal\" or \"read-only\"); left out", r->file);
        return;
    }
    r->out->all_mount = m;
    r->out->all_read_only = ro;
}

static struct diskk_rule *rule_slot(struct diskk_rules *out, uint32_t serial)
{
    for (size_t i = 0; i < out->count; i++)
        if (out->rules[i].serial == serial)
            return &out->rules[i];
    return NULL;
}

static void read_volume(struct reader *r, const struct doc *d, const char *section)
{
    static const char *const keys[] = { "name", "place", "access", "mount", "usb_vendor",
                                        "usb_product", "usb_serial", NULL };
    uint32_t serial;
    if (!diskk_serial_parse(section + strlen(SECTION_PREFIX), &serial) || serial == 0) {
        say(r, "%s: [%s] isn't \"volume-\" and a serial number like 1A2B-3C4D (left out)",
            r->file, section);
        return;
    }
    if (!keys_known(r, d, section, keys))
        return;
    /* Root's rule for a volume replaces the defaults' one whole. */
    struct diskk_rule rule = { .serial = serial, .mount = DISKK_MOUNT_AUTO };
    bool bad = false;
    const char *name = string_of(d, section, "name", &bad);
    const char *place = string_of(d, section, "place", &bad);
    const char *access = string_of(d, section, "access", &bad);
    const char *mount = string_of(d, section, "mount", &bad);
    const char *vendor = string_of(d, section, "usb_vendor", &bad);
    const char *product = string_of(d, section, "usb_product", &bad);
    const char *usb_serial = string_of(d, section, "usb_serial", &bad);
    if (bad) {
        say(r, "%s: [%s]: every value is a string in quotes (left out)", r->file, section);
        return;
    }
    if (name != NULL)
        strlcpy(rule.name, name, sizeof rule.name);
    if (place != NULL && place[0] != '\0') {
        if (strlen(place) >= sizeof rule.place || !diskk_place_allowed(place)) {
            say(r, "%s: [%s]: place \"%s\" can't be used: one new name directly under /, "
                "letters, digits, '-' and '_', at most 32, not /disk or /diskN or a system "
                "folder (left out)", r->file, section, place);
            return;
        }
        strlcpy(rule.place, place, sizeof rule.place);
    }
    if ((access != NULL && !word_access(access, &rule.read_only)) ||
        (mount != NULL && !word_mount(mount, &rule.mount))) {
        say(r, "%s: [%s]: access is \"normal\" or \"read-only\", mount \"auto\" or \"never\" "
            "(left out)", r->file, section);
        return;
    }
    rule.access_set = access != NULL;
    rule.mount_set = mount != NULL;
    /* A whole identity or none (K1436): a rule that names part of one
     * would bind to less than the person meant. */
    if (vendor != NULL || product != NULL || usb_serial != NULL) {
        if (vendor == NULL || product == NULL || usb_serial == NULL ||
            !usb_id_parse(vendor, &rule.identity.usb_vendor) ||
            !usb_id_parse(product, &rule.identity.usb_product) ||
            !usb_serial_text_ok(usb_serial)) {
            say(r, "%s: [%s]: usb_vendor and usb_product (four hex digits each) and "
                "usb_serial (as diskk's log shows it) go together, all three "
                "(left out)", r->file, section);
            return;
        }
        strlcpy(rule.identity.usb_serial, usb_serial, sizeof rule.identity.usb_serial);
        rule.bound = true;
    }
    struct diskk_rule *slot = rule_slot(r->out, serial);
    if (slot == NULL) {
        if (r->out->count == DISKK_RULES_MAX) {
            say(r, "%s: more than %d volumes have rules: [%s] is left out", r->file,
                DISKK_RULES_MAX, section);
            return;
        }
        slot = &r->out->rules[r->out->count++];
    }
    *slot = rule;
}

static void read_text(struct reader *r, const char *text, size_t size)
{
    if (text == NULL)
        return;
    struct doc d = { 0 };
    int err = settings_doc_parse(&d, text, size, parse_problem, r);
    if (err < 0) {
        say(r, "%s can't be read (%s): no rules from it", r->file, error_name(-err));
        return;
    }
    /* Each section once, in the file's order. */
    for (size_t i = 0; i < d.count; i++) {
        const struct line *l = &d.lines[i];
        if (l->kind != LINE_SECTION)
            continue;
        bool seen = false;
        for (size_t j = 0; j < i; j++)
            seen |= d.lines[j].kind == LINE_SECTION && strcmp(d.lines[j].section, l->section) == 0;
        if (seen)
            continue;
        if (strcmp(l->section, "all") == 0)
            read_all(r, &d);
        else if (strncmp(l->section, SECTION_PREFIX, strlen(SECTION_PREFIX)) == 0)
            read_volume(r, &d, l->section);
        else
            say(r, "%s, line %u: no section [%s] (only [all] and [volume-SERIAL]; left out)",
                r->file, l->number, l->section);
    }
    /* Keys before the first section have none. */
    for (size_t i = 0; i < d.count; i++)
        if (d.lines[i].kind == LINE_ENTRY && d.lines[i].section[0] == '\0') {
            say(r, "%s, line %u: \"%s\" is outside any section (left out)", r->file,
                d.lines[i].number, d.lines[i].key);
            break;
        }
    settings_doc_free(&d);
}

void diskk_rules_read(struct diskk_rules *out, const char *defaults, size_t defaults_size,
                      const char *own, size_t own_size, diskk_report_fn report, void *context)
{
    memset(out, 0, sizeof *out);
    out->all_mount = DISKK_MOUNT_AUTO;
    struct reader r = { out, report, context, "the defaults (/res/defaults/disks.conf)" };
    read_text(&r, defaults, defaults_size);
    r.file = "root's disks.conf";
    read_text(&r, own, own_size);
}

const struct diskk_rule *diskk_rule_for(const struct diskk_rules *r, uint32_t serial)
{
    if (serial == 0)
        return NULL;
    for (size_t i = 0; i < r->count; i++)
        if (r->rules[i].serial == serial)
            return &r->rules[i];
    return NULL;
}

/* ---------------------------------------------------------- deciding -- */

void diskk_decide(const struct diskk_rules *r, const struct volume_device *v,
                  const struct diskk_identity *id, struct diskk_decision *out)
{
    memset(out, 0, sizeof *out);
    out->action = DISKK_LEAVE;
    out->place = "";
    if (v->flags & (VOLUME_MOUNTED | VOLUME_EJECTED))
        return;
    const struct diskk_rule *rule = diskk_rule_for(r, v->serial);
    /*
     * A rule bound to a whole identity (K1436) is that disk's alone: on
     * any other disk - one that copied the volume's serial, or has no
     * identity - it doesn't apply, and the volume is one without a rule.
     * On its disk it decides alone, so it may mount a volume [all] says
     * waits, or make writable one [all] makes read-only: the person
     * named the very disk. Only by saying so, though: what the rule
     * leaves out (`access`, `mount`) is [all]'s, so a rule written only
     * to choose a place widens nothing (review of K1430, L2). (The
     * kernel's own gates, usbdisk=rw above all, hold whatever a rule
     * says.)
     */
    if (rule != NULL && rule->bound) {
        if (id == NULL || !identity_equal(&rule->identity, id)) {
            out->other_disk = true;
            rule = NULL;
        } else {
            out->rule = rule;
            out->bound = true;
            enum diskk_mount mount = rule->mount_set ? rule->mount : r->all_mount;
            out->by_rule = rule->mount_set;
            if (mount == DISKK_MOUNT_NEVER) {
                out->action = DISKK_SKIP_RULE;
                return;
            }
            out->action = DISKK_MOUNT;
            out->place = rule->place;
            out->read_only = rule->access_set ? rule->read_only : r->all_read_only;
            out->by_rule = rule->access_set && rule->read_only;   /* read-only by it */
            return;
        }
    }
    /*
     * A serial number is 32 bits anyone can write into a stick's boot
     * sector, so a rule by the serial alone can choose a place or take
     * rights away, never give any (docs/SERVICES.md section 15; audit 16
     * M2): [all]'s "never" and "read-only" hold whatever a volume's rule
     * says, and a rule only narrows them further.
     */
    out->rule = rule;
    bool never = r->all_mount == DISKK_MOUNT_NEVER ||
                 (rule != NULL && rule->mount == DISKK_MOUNT_NEVER);
    if (never) {
        out->action = DISKK_SKIP_RULE;
        out->by_rule = rule != NULL && rule->mount == DISKK_MOUNT_NEVER;
        return;
    }
    out->action = DISKK_MOUNT;
    out->place = rule != NULL ? rule->place : "";
    out->read_only = r->all_read_only || (rule != NULL && rule->read_only);
    out->by_rule = rule != NULL && rule->read_only && !r->all_read_only;
}

bool diskk_mount_error_passing(int err)
{
    return err == -ENOMEM || err == -EBUSY || err == -EINTR || err == -EAGAIN;
}

bool diskk_mount_again(int err, unsigned tries)
{
    return diskk_mount_error_passing(err) && tries < DISKK_MOUNT_TRIES;
}

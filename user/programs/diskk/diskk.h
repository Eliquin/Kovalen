/*
 * diskk.h - the disk service (docs/SERVICES.md section 15).
 *
 * initk starts it with PROCESS_SPAWN_DISK_SERVICE, as the service account
 * diskk. It attaches to the kernel (abi/volume.h's DISK_SVC_*), and from
 * then on decides which volumes are mounted and where: whenever the
 * volumes change it reads the list (VOLUME_LIST), and mounts each new one
 * that waits - at its rule's folder, read-only if its rule says so, or not
 * at all if its rule (or [all]) says never. The kernel checks every
 * request; the system disk is the kernel's and is never diskk's to choose.
 *
 * THE RULES: /res/defaults/disks.conf (what Kovalen comes with) under
 * root's own disks.conf, which only the kernel can read for diskk
 * (DISK_SVC_RULES). Read again whenever a volume appears. A section with
 * a mistake is left out whole - that volume gets no rule - and logged.
 */
#ifndef DISKK_H
#define DISKK_H

#include "kovalen.h"

#define DISKK_RULES_MAX   64
#define DISKK_NAME_MAX    48
#define DISKK_PLACE_MAX   (DISK_SVC_PLACE_MAX + 1)

enum diskk_mount { DISKK_MOUNT_AUTO, DISKK_MOUNT_NEVER };

/*
 * A disk's whole identity (K1436; abi/volume.h DISK_SVC_IDENTITY): the
 * USB vendor and product ids and its serial number as text. The text is
 * the serial's code units when every one is printable ASCII other than
 * '"' and '\\' ("4C530001230911116025"); otherwise - or when it starts
 * "hex:" itself - "hex:" and the bytes as sent, two lower-case hex digits
 * each ("hex:e900"), so no two serials share a text. A disk without a USB serial has none.
 */
#define DISKK_SERIAL_TEXT_MAX (4 + 2 * DISK_SVC_IDENTITY_SERIAL_MAX + 1)
struct diskk_identity {
    uint16_t usb_vendor, usb_product;
    char     usb_serial[DISKK_SERIAL_TEXT_MAX];
};
/* From the kernel's answer; false if it names no identity (not USB, or
 * no serial number, or a length past the field). */
bool diskk_identity_from(const struct disk_svc_identity *in, struct diskk_identity *out);

struct diskk_rule {
    uint32_t serial;
    /* usb_vendor, usb_product and usb_serial, all three or none: the rule
     * is then this disk's only (and may admit it past [all]). */
    bool     bound;
    struct diskk_identity identity;
    char     name[DISKK_NAME_MAX];          /* for people; only logged         */
    char     place[DISKK_PLACE_MAX];        /* "" = the next /diskN            */
    bool     read_only;
    enum diskk_mount mount;
    /* Whether the rule says `access` / `mount` itself. A bound rule that
     * leaves one out takes [all]'s (review of K1430, L2): only an explicit
     * "normal" or "auto" admits its disk past [all]. */
    bool     access_set;
    bool     mount_set;
};

struct diskk_rules {
    enum diskk_mount all_mount;             /* volumes without a rule          */
    bool     all_read_only;
    struct diskk_rule rules[DISKK_RULES_MAX];
    size_t   count;
    size_t   problems;                      /* sections or lines left out      */
};

/* Problems are reported through this (the log, or the selftest). */
typedef void (*diskk_report_fn)(void *context, const char *message);

/* Read the rules: `defaults` (may be NULL) under `own` (may be NULL), each
 * `size` bytes. Never fails: what can't be read is reported and left out. */
void diskk_rules_read(struct diskk_rules *out, const char *defaults, size_t defaults_size,
                      const char *own, size_t own_size, diskk_report_fn report, void *context);
/* The rule for this serial number, or NULL (serial 0: never one). A
 * bound rule is returned too: diskk_decide checks the identity. */
const struct diskk_rule *diskk_rule_for(const struct diskk_rules *r, uint32_t serial);
/* "1A2B-3C4D" -> 0x1A2B3C4D; false if it isn't that form. */
bool diskk_serial_parse(const char *text, uint32_t *out);
void diskk_serial_format(uint32_t serial, char out[10]);
/* The kernel's rule for a place (fs/storage.c storage_place_allowed),
 * checked again here so a rule that would be refused is reported as the
 * rule's mistake. */
bool diskk_place_allowed(const char *place);

/* What to do with a volume from VOLUME_LIST. */
enum diskk_action {
    DISKK_LEAVE,                            /* mounted, ejected, or done       */
    DISKK_SKIP_RULE,                        /* a rule (or [all]) says never    */
    DISKK_MOUNT,
};
struct diskk_decision {
    enum diskk_action action;
    const struct diskk_rule *rule;          /* or NULL                         */
    const char *place;                      /* DISKK_MOUNT: "" or a folder     */
    bool read_only;
    bool by_rule;                           /* the volume's own rule said never
                                             * (SKIP) or read-only (MOUNT), not
                                             * [all]                           */
    bool bound;                             /* its rule is bound to this disk's
                                             * identity: it decides alone      */
    bool other_disk;                        /* its serial's rule is bound to
                                             * another disk: not applied       */
};
/* `id`: the volume's disk's identity, or NULL (none, or not asked - it
 * is needed only when the volume's rule is bound). */
void diskk_decide(const struct diskk_rules *r, const struct volume_device *v,
                  const struct diskk_identity *id, struct diskk_decision *out);

/* A mount that failed with `err`: is it a passing refusal (no memory
 * now, busy for a moment, interrupted) worth trying again? And after
 * `tries` failed tries, is there another (at most DISKK_MOUNT_TRIES in
 * all)? A lasting one (a bad file system, a refused folder, ejected,
 * pulled out) is never tried again (audit 16 L4). */
#define DISKK_MOUNT_TRIES 5
bool diskk_mount_error_passing(int err);
bool diskk_mount_again(int err, unsigned tries);

int diskk_selftest(void);

#endif

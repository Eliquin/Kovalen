/*
 * boot_policy.h - what a boot does when its files are not exactly the
 * files that were built (PLAN.md, Boot hardening item 3; the design is
 * docs/SECURE_BOOT.md, "The boot policy").
 *
 * TWO POLICIES, chosen when the kernel is BUILT (never at the boot menu,
 * never by a file on the stick - either could be changed along with the
 * files it is meant to judge):
 *
 *   development (`make`, kovalen.iso)
 *       Today's behaviour, said loudly: a file that fails its check is
 *       left out and the boot goes on. When a release build would have
 *       stopped, the log says so ("a release build would have stopped
 *       here").
 *   release (`make release`, kovalen-release.iso)
 *       The critical files fail CLOSED: no services start, the kernel's
 *       rescue console opens with the reason. An optional file that fails
 *       is left out with a warning and the boot goes on. With no usable
 *       list, every file is left out (none could be checked). The kernel
 *       tests (`selftest`) never run.
 *
 * The boot option `bootpolicy=release` makes a development build judge
 * like a release build (to try it); nothing makes a release build looser.
 *
 * WHAT IS CRITICAL: the files without which the system is not the system
 * that was built - the kernel; initk, securityk, sessionk (process 1 and
 * the services it starts); login and the desktop (where passwords are
 * typed); and every service file (/boot/res/services/: what process 1
 * starts, as whom). Each must be in the list of hashes, be loaded, and
 * match. Everything else is optional: a picture, a game, a default
 * setting, firmware, a theme (/boot/res/themes/: left out, programs draw
 * with the dark theme built into the toolkit), the font file
 * (/boot/res/fonts/: left out, every
 * program draws with the two fonts built into the library, the login
 * and secure screens included). Leaving an optional file out is always
 * safe - a file that is left out is never read or run - so the
 * difference between the classes is only whether the boot goes on.
 *
 * THE LIST (/boot/limine/hashes.b2, b2sum's format) is read strictly,
 * once: every line "<128 lowercase hex digits>  <path>" (or " *" before
 * the path), paths absolute under /boot/ without "." or ".." parts, no
 * path twice, and a newline after the last line. One line that breaks a
 * rule makes the whole list damaged - a list that has been tampered with
 * is not trusted for any file. No list, an empty list and a damaged list
 * each stop a release boot. A release kernel also carries the hash of its
 * own list (without the kernel's line, boot_policy_built_list): a list
 * that is well formed but rewritten - to match a changed file - is
 * FOREIGN and stops the boot too.
 *
 * Secure Boot is reported, never required: a release stick also starts
 * on a machine with Secure Boot off (the owner's laptop). Then nothing
 * checked the boot loader and limine.conf, and the report says so.
 */
#ifndef BOOT_BOOT_POLICY_H
#define BOOT_BOOT_POLICY_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "lib/blake2b.h"

enum boot_policy {
    BOOT_POLICY_DEVELOPMENT = 1,
    BOOT_POLICY_RELEASE     = 2,
};

/* The policy this kernel was built with (boot_policy_built.c). */
enum boot_policy boot_policy_built(void);

/* A release kernel's own copy of its list's fingerprint: the BLAKE2B hash
 * (128 lowercase hex digits) of the list WITHOUT its /boot/kernel.elf
 * line - the part made before the kernel was linked (GNUmakefile,
 * build/release/files.b2). NULL for a development kernel. With it, a list
 * rewritten to match a changed file is refused: whoever can change the
 * files on the stick can write a list for them, but not one with this
 * hash, unless they change the kernel too - and the kernel is the file
 * the firmware and Limine check (docs/SECURE_BOOT.md). */
const char *boot_policy_built_list(void);

/* The policy of this boot: the built one, made stricter by the boot
 * option bootpolicy=release. `cmdline` is the kernel command line
 * (NULL: none). `ignored` is required (never NULL): *ignored is set when
 * the command line asked to loosen a release build
 * (bootpolicy=development), which is never done. A `built` that is
 * neither policy counts as release: an unknown policy fails closed (G3c),
 * here and in the two functions below. */
enum boot_policy boot_policy_choose(enum boot_policy built, const char *cmdline, bool *ignored);

const char *boot_policy_name(enum boot_policy policy);   /* "development", "release" */

/* ----------------------------------------- the options that weaken -- */

/*
 * The boot options that switch a protection off (PLAN.md K155):
 * iommu=off, iommu=lax, intremap=off, securityk=off (and securityd=off,
 * service.securityk=off - the same switch by its other names),
 * execpolicy=off, reset-root-password, test-keep-default-password.
 * NULL-terminated. Beside the list, every service.NAME=off (initk's
 * switch for any service) counts as weakening too. A RELEASE kernel ignores each and says so in the log:
 * typed at the boot menu by whoever sits at the laptop, none should turn
 * a protection off. A development kernel takes them as before.
 *
 * The gates nvme=rw, sata=rw and usbdisk=rw are NOT here: they let the owner write
 * to a disk on purpose, and work the same on both builds.
 */
extern const char *const boot_policy_weakening[];

/* Is the weakening option `word` on `cmdline` (NULL: none) and taken
 * under `built`? `ignored` is required (never NULL): *ignored is set when
 * it is there but `built` is a release build - or not a known policy,
 * which counts as release - which never takes it. */
bool boot_policy_takes_weakening(enum boot_policy built, const char *cmdline, const char *word,
                                 bool *ignored);

/* The boot options in effect under `built`: `cmdline` (NULL: none) with
 * the weakening options a release build ignores left out, the words one
 * space apart, into `out` (`size` bytes, always ended by a '\0'; a word
 * that does not fit is left out whole). What user space is shown as the
 * boot options (initk, the System Monitor), so an option that was
 * ignored is never read as in effect. Returns the length written. */
size_t boot_policy_options_in_effect(enum boot_policy built, const char *cmdline, char *out,
                                     size_t size);

/* --------------------------------------------------------- the files -- */

enum boot_file_class { BOOT_FILE_OPTIONAL, BOOT_FILE_CRITICAL };

/* The class of a boot file by its path on the stick ("/boot/bin/initk"). */
enum boot_file_class boot_policy_class(const char *path);

/* The critical files every boot must have (listed, loaded, matching):
 * NULL-terminated. Service files are critical too, but which ones there
 * are is the list's to say. */
extern const char *const boot_policy_required[];

#define BOOT_PATH_MAX        128        /* longest path a list may hold     */
#define BOOT_LIST_MAX_BYTES  (256u * 1024u)
#define BOOT_LIST_LINE_MIN   (2 * BLAKE2B_SIZE + 2 + 7)  /* "/boot/x" */

/* --------------------------------------------------------- the list -- */

enum boot_list_state {
    BOOT_LIST_ABSENT,           /* no /boot/limine/hashes.b2 was loaded */
    BOOT_LIST_EMPTY,            /* loaded, but empty                    */
    BOOT_LIST_DAMAGED,          /* a line breaks the format (see above) */
    BOOT_LIST_FOREIGN,          /* well formed, but not the list a release
                                 * kernel was built with (boot_list_bind) */
    BOOT_LIST_VALID,
};

/* One line of the list, as an index into it (the list stays where the
 * boot loader put it; nothing is copied). */
struct boot_list_entry {
    uint32_t line;              /* offset of the line in the list       */
    uint16_t path_length;
    uint8_t  seen;              /* a loaded file had this path          */
    uint8_t  reserved;
};

struct boot_list {
    const char *text;
    size_t size;
    struct boot_list_entry *entries;   /* sorted by path */
    size_t count, capacity;
    enum boot_list_state state;
    uint32_t bad_line;          /* DAMAGED: the first bad line (1-based) */
    char problem[64];           /* DAMAGED: what is wrong with it       */
};

/* Read `text` (NULL: there is no list) into `list`, using `entries`
 * (`capacity` of them) as its table. Never fails: the outcome is
 * list->state. */
void boot_list_read(struct boot_list *list, const char *text, size_t size,
                    struct boot_list_entry *entries, size_t capacity);

/* A VALID list that does not hash to `expected_hex` (boot_policy_built_
 * list; NULL: nothing to compare) once its /boot/kernel.elf line is taken
 * out becomes FOREIGN, listing nothing. */
void boot_list_bind(struct boot_list *list, const char *expected_hex);

enum boot_list_answer { BOOT_LIST_MATCH, BOOT_LIST_MISMATCH, BOOT_LIST_UNLISTED };

/* Look a file up in a VALID list (binary search) and mark its entry
 * seen. `path_length` bytes of `path`. */
enum boot_list_answer boot_list_check(struct boot_list *list, const char *path,
                                      size_t path_length, const uint8_t hash[BLAKE2B_SIZE]);

/* ------------------------------------------------------ the verdict -- */

enum boot_file_outcome {
    BOOT_FILE_MATCHED,          /* in the list, same hash: used          */
    BOOT_FILE_CHANGED,          /* in the list, other hash: left out     */
    BOOT_FILE_UNLISTED,         /* not in the list: left out             */
    BOOT_FILE_UNCHECKED,        /* no usable list (development): used    */
};

/* One file the boot loader gave the kernel. path, data and size in;
 * outcome and critical out. data NULL: the file is not there (only the
 * kernel's own file can be so: the boot loader didn't say where it is). */
struct boot_file {
    const char *path;
    const void *data;
    size_t size;
    enum boot_file_outcome outcome;
    bool critical;
};

enum boot_verdict {
    BOOT_VERDICT_MET = 1,       /* every file checked and matching      */
    BOOT_VERDICT_DEGRADED,      /* optional files left out: boots on    */
    BOOT_VERDICT_UNCHECKED,     /* development: no usable list           */
    BOOT_VERDICT_RESCUE,        /* release: the rescue console, not the
                                 * services                             */
};

#define BOOT_POLICY_REASON_MAX 160

struct boot_policy_result {
    enum boot_policy policy;
    enum boot_verdict verdict;
    enum boot_list_state list;
    uint32_t list_entries;
    uint32_t checked;           /* files compared with their hash       */
    uint32_t changed;           /* ... and different                    */
    uint32_t unlisted;          /* files not in the list                */
    uint32_t missing;           /* critical files listed but not loaded */
    uint32_t critical_problems; /* critical files changed, unlisted,
                                 * missing or not in the list           */
    uint32_t left_out;          /* files left out (of any class)        */
    bool     kernel_checked;    /* the kernel's own file was compared   */
    /* A critical problem, or a list a release boot can't go on without:
     * set under either policy. Under release the verdict is RESCUE; under
     * development the boot goes on and the log says a release build would
     * have stopped. */
    bool     fails_closed;
    char     reason[BOOT_POLICY_REASON_MAX];   /* the first such problem */
    char     first_problem[64]; /* the first file left out, its path    */
};

/*
 * Judge one boot: every file against the list, under `policy`. Hashes
 * each file (BLAKE2B), fills in each file's outcome and the result. Pure:
 * no log, no side effects beyond `files`, `list` (seen marks) and `out`.
 * `files` may hold the kernel's own file under "/boot/kernel.elf".
 */
void boot_policy_judge(enum boot_policy policy, struct boot_list *list,
                       struct boot_file *files, size_t count, struct boot_policy_result *out);

#endif

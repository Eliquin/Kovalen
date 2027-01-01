/*
 * apps.h - INSTALLED APPS: /InstalledApps and the list of installed apps
 * (PLAN.md "After Stage F", items 2-6; debt K13).
 *
 * WHAT AN APP IS
 * One self-contained folder, /InstalledApps/NAME/, holding app.conf, its
 * program and its files - nothing else, no links, everything root's and
 * read-only to everyone else. It travels as one file, NAME.kapp (the
 * folder packed as a zip: user/programs/kondensar/install.c). Apps never
 * depend on other apps; an app's data is in each person's home
 * (~/AppData/NAME), never in its folder.
 *
 * WHERE: ONLY ON THE PERSISTENT PARTITION
 * /InstalledApps shows Kovalen/Apps on the encrypted homes volume (the
 * boot stick's own partition, "Keep your files on this stick";
 * session/vault.h), bound there by session/homes.c while /home is on it.
 * Without that volume there is no /InstalledApps and nothing can be
 * installed (-ENODEV: the installer says how to set it up). Never in RAM.
 *
 * THE LIST OF INSTALLED APPS (root's, kept like the execution policy)
 * The file `installed-apps` in the security store (Kovalen/System on the
 * same volume, security/store.c): only the security service - or the
 * kernel itself - may change it; root's programs can't. Format
 * (apps_list_parse, strictly: one wrong byte and the whole file is
 * refused, so then no installed app runs):
 *
 *   # comments (whole lines starting with '#')
 *   kovalen-installed-apps 1                      the first other line
 *   app<TAB>NAME<TAB>GEN<TAB>PROGRAM<TAB>B2       one line per app
 *   # end of the installed apps                   the last line (K500)
 *
 *   NAME     the app's folder: 1-32 of a-z 0-9 - _, starting with a
 *            letter or digit (apps_name_ok); unique in the file
 *   GEN      16 lowercase hex digits: which install of it (its folder
 *            was ".install-NAME-GEN" while it was being installed)
 *   PROGRAM  the program's path inside the folder ("hello",
 *            "bin/hello"): parts of A-Z a-z 0-9 . _ -, not starting with
 *            '.', at most 4 parts, 1-127 bytes (apps_program_ok)
 *   B2       128 lowercase hex digits: the BLAKE2b-512 of the app's
 *            MANIFEST, below
 * Every line ends with '\n' (no '\r'); at most APPS_MAX apps.
 * The end line is a comment, so an older build reads a newer list; a
 * list without it (written before K500) still reads as before. It only
 * decides a lone `installed-apps.new` (a first save cut before its
 * rename, security_store_settle): a prefix cut between two lines parses,
 * but never has the end line, so it is kept aside, never promoted.
 *
 * THE MANIFEST (never stored: computed from the folder at install and at
 * every start of the program, apps.c)
 *   kovalen-app-manifest 1\n
 *   d<TAB>PATH\n                         a folder
 *   f<TAB>SIZE<TAB>B2<TAB>PATH\n         a file: its size (decimal) and the
 *                                        BLAKE2b-512 of its bytes
 * one line for everything in the folder, by PATH (relative, '/'-separated)
 * in byte order. So the one hash in the list covers every name, every
 * size and every byte of the app: a changed byte, an added, removed or
 * renamed file all give another hash.
 *
 * THE HASH RULE (security/policy.c asks apps_check_image)
 * A program under /InstalledApps runs only if it is the PROGRAM of a NAME
 * on the list and the app's manifest, computed now - the program's own
 * bytes read through the very open file that will be mapped, with writing
 * to it already denied - has the list's hash. Otherwise -EUNTRUSTED, and
 * the log says "install it again". A "yes" is kept while every file and
 * folder of the app keeps its change stamp (fs/vfs.h, struct vfs_stamp):
 * the next start of an unchanged app checks the stamps instead of hashing
 * it all again (apps.c, THE VERDICT CACHE: why that is the same verdict).
 */
#ifndef SECURITY_APPS_H
#define SECURITY_APPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "abi/security.h"
#define APPS_MAX              SECURITY_APPS_MAX   /* (K224: 32 before) the list fits
                                           * SECURITY_REQUEST_DATA_MAX: apps_list.c
                                           * checks it at compile time */
#define APPS_NAME_MAX         32          /* bytes, without the '\0'           */
#define APPS_PROGRAM_MAX      127
#define APPS_GEN_DIGITS       16
#define APPS_HASH_HEX         128
/* One line of the list at its longest: "app" TAB NAME TAB GEN TAB
 * PROGRAM TAB B2 NL. */
#define APPS_LIST_LINE_MAX    (3 + 1 + APPS_NAME_MAX + 1 + APPS_GEN_DIGITS + 1 + \
                               APPS_PROGRAM_MAX + 1 + APPS_HASH_HEX + 1)
#define APPS_LIST_FILE        "installed-apps"   /* in the security store     */
#define APPS_LIST_HEADER      "kovalen-installed-apps 1"
#define APPS_LIST_END         "# end of the installed apps\n"
#define APPS_MANIFEST_HEADER  "kovalen-app-manifest 1"
#define APPS_PATH             "/InstalledApps"
#define APPS_DISK_FOLDER      "Kovalen/Apps"     /* on the encrypted homes    */
/* In the apps' folder: each app's manifest as installed, NAME (apps.c,
 * THE RECORD; for `apps check`, never for the hash rule). */
#define APPS_RECORDS          ".manifests"
/* A whole app: what one start may hash. */
#define APPS_FILES_MAX        4096
#define APPS_BYTES_MAX        (512ull << 20)
#define APPS_DEPTH_MAX        8
#define APPS_ENTRY_PATH_MAX   255

struct app_entry {
    char    name[APPS_NAME_MAX + 1];
    char    gen[APPS_GEN_DIGITS + 1];
    char    program[APPS_PROGRAM_MAX + 1];
    uint8_t hash[64];
};

/*
 * THE NETWORK LINE (docs/AI.md FR-05; G7). An app's app.conf may say
 *   network = yes        it needs the network
 *   network = no         it never uses it: the kernel refuses it sockets
 * (user/include/appconf.h has the whole file). The kernel reads only this
 * line, at every start of the app's program, from the app's folder - the
 * same folder the hash rule has just checked (app.conf is in the
 * manifest), so the line is the one that was installed. Without the line
 * the app keeps the network for now (the owner's decision, G7), and the
 * log says so once per app per boot. Programs in /bin are the system's
 * and keep it. net/netaccess.c applies the answer.
 */
#define APPS_CONF_FILE        "app.conf"
#define APPS_CONF_MAX         4096        /* = APPCONF_MAX (appconf.h)       */
enum apps_network {
    APPS_NETWORK_UNDECLARED = 0,          /* no `network` line               */
    APPS_NETWORK_YES        = 1,
    APPS_NETWORK_NO         = 2,
};

/* ------------------------------------------- apps_list.c (no kernel) -- */

/* The `network` line of an app.conf's text: an enum apps_network, or
 * -EINVAL when the file is not one the installer could have accepted
 * around that line (longer than APPS_CONF_MAX, a control character, a
 * line that is not `key = value`, the line twice, a value other than
 * yes or no). For every file appconf_parse accepts, the answer is its
 * `network` field (the fuzzer checks both against each other). */
int    apps_conf_network(const char *text, size_t size);

bool apps_name_ok(const char *name);
bool apps_program_ok(const char *program);
bool apps_gen_ok(const char *gen);
/* May a name inside an app's folder be in a manifest (one part: no '/',
 * not "." or "..", no control characters, no TAB, 1-255 bytes)? */
bool apps_part_ok(const char *part, size_t length);

/* Parse the list: 0 and *count_out, or -EINVAL (the whole file is
 * refused). `out` holds APPS_MAX entries. */
int    apps_list_parse(const char *text, size_t size, struct app_entry *out, size_t *count_out);
/* Format `count` entries: the bytes written (always < size when size is
 * at least apps_list_size(count)), 0 if it doesn't fit. */
size_t apps_list_format(char *out, size_t size, const struct app_entry *entries, size_t count);
size_t apps_list_size(size_t count);
/* Does the text end with APPS_LIST_END as a line of its own - written
 * whole by apps_list_format, not cut short (K500)? */
bool   apps_list_complete(const char *text, size_t size);

/* -------------------------------------------------- apps.c (kernel) -- */

struct vfs_file;
struct filesystem;
struct security_app;

/*
 * session/homes.c: the apps' folder is `dir` (absolute: APPS_PATH, the
 * bind of the encrypted homes' Kovalen/Apps) on `fs`, which must also hold
 * the security store. NULL fs: there is none (homes in memory or on a
 * FAT32 disk): nothing can be installed and nothing there runs.
 * The list is read (and an install cut short finished or undone) by
 * apps_load_store, which security_store_attach calls.
 */
void apps_attach(struct filesystem *fs, const char *dir);
void apps_detach(void);
void apps_load_store(void);
/* Is there a place for apps now? */
bool apps_available(void);
/* For the test runner (K1311): the place for apps (fs, dir[FILE_PATH_MAX])
 * now; false if there is none. */
bool apps_test_get(struct filesystem **fs_out, char *dir);

/*
 * The hash rule (policy.c). apps_in_place: is this open file in the apps'
 * folder (its path under it, on its file system)? Then only
 * apps_check_image decides: `image` is the program's open file, writing
 * to it denied; 0 if it is an installed app's program and the app is
 * exactly as installed, -EUNTRUSTED otherwise (`why` says why, for the
 * log; may be NULL).
 */
bool apps_in_place(const struct vfs_file *file);
int  apps_check_image(struct vfs_file *image, char *why, size_t why_size);
/* Tests: how many times a start hashed a whole app (not answered by the
 * verdict cache, apps.c). */
uint64_t apps_test_hashes(void);
/* The last reason the app NAME was refused, for `run` (false: none). */
bool apps_refusal(const char *name, char *why, size_t why_size);

/* The installed app whose folder holds the open file `image` (a program
 * the hash rule let run): its name to `app_out` (APPS_NAME_MAX + 1) and
 * its network line (enum apps_network). 0; -ENOENT if `image` is not in
 * an app's folder (a system program); another error if app.conf could
 * not be read or is damaged (-EINVAL) - the caller then refuses the
 * network, as for "no" (net/netaccess.c). A missing app.conf is
 * APPS_NETWORK_UNDECLARED. */
int  apps_network_of(const struct vfs_file *image, char *app_out, int *network_out);

/* spawn's "NAME": the program of the installed app NAME
 * ("/InstalledApps/NAME/PROGRAM", FILE_PATH_MAX), if there is one. */
bool apps_program_path(const char *name, char *out);

/*
 * Installing (SYS_SECURITY's SECURITY_APP_*; root only, checked by the
 * caller). begin: a new hidden folder for NAME in the apps' folder, its
 * path to `staging_out` (FILE_PATH_MAX). commit: that folder, filled,
 * becomes the app (see apps.c for the steps and what a power cut leaves).
 * begin refuses (-EEXIST) a name /bin has or kosh keeps for itself
 * (security/shell_names.h): a typed name means one thing (K655).
 * abort: it goes. remove: the app goes, its data in the homes stays.
 */
int  apps_begin(const char *name, char *staging_out);
int  apps_commit(const char *name, const char *staging, const char *program);
int  apps_abort(const char *staging);
int  apps_remove(const char *name);
/* SECURITY_APP_LIST: up to `max` into `out`; how many there are, or
 * -ENODEV (no place for apps). */
long apps_list(struct security_app *out, size_t max);
/* SECURITY_APP_CHECK (`apps check NAME`): everything that differs between
 * the app's folder now and its manifest as installed, one line each,
 * "KIND<TAB>PATH\n" (abi/security.h lists the kinds), into `out` (`size`
 * bytes, NUL-terminated, whole lines only). How many there are (0: the
 * app is exactly as installed), even when not all fit; -ENOENT no such
 * app, -ENODEV no place for apps, -EFBIG past APPS_FILES_MAX or
 * APPS_BYTES_MAX, or an error reading. */
long apps_check_files(const char *name, char *out, size_t size);

/* Tests: stop apps_commit at a point (1: before the list is written, 2:
 * after it, before the folders are renamed) as a power cut would - nothing
 * after it is done, nothing is cleaned up; -EINTR. 0: off. */
void apps_test_cut(int point);

#endif

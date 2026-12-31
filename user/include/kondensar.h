/*
 * kondensar.h - Kondensar, Kovalen's archive library: zip, tar, tar.gz
 * and gzip, read and written, with extraction that can't be turned against
 * the person extracting. The `kondensar` command (user/programs/kondensar)
 * is built on it, and so will be the Kondensar window and Files' "Extract
 * here" / "Compress" menu.
 *
 *   kz_archive *a;
 *   struct kz_result r;
 *   if (kz_open("/home/ana/photos.zip", NULL, &a, &r) != KZ_OK) {
 *       printf("%s\n", r.message);              (says what and why)
 *       return;
 *   }
 *   for (size_t i = 0; i < kz_entry_count(a); i++)
 *       printf("%s\n", kz_entry_at(a, i)->name);
 *   struct kz_extract_options o;
 *   kz_extract_options_default(&o);
 *   kz_extract(a, "/home/ana/Photos", NULL, 0, &o, &r);   (all entries)
 *   kz_close(a);
 *
 * FORMATS (told apart by their CONTENT; the name's extension is only used
 * when creating, to choose one)
 *   zip       stored and deflate; ZIP64 (big files, more than 65535
 *             entries, archives past 4 GiB) read and written; data
 *             descriptors; names in UTF-8 (flag bit 11) or CP437; every
 *             entry's CRC-32 checked. Encrypted entries and other methods
 *             (bzip2, LZMA, Deflate64, ...) are refused with a message.
 *   tar       ustar and pax (long names, big sizes) read and written; GNU
 *             long names read. Files and folders; links, devices and
 *             FIFOs are skipped with a warning, never created.
 *   tar.gz    tar inside gzip (.tar.gz, .tgz).
 *   gzip      one file (.gz); several gzip members one after another are
 *             one file, as gzip itself reads them.
 *
 * SAFETY (every one is checked before the first byte is written)
 *   - Names are relative: an absolute name, a drive letter ("C:"), a ".."
 *     part, or a "\" used to sneak one in (it counts as a separator) is
 *     refused: KZ_ERR_UNSAFE_PATH. Nothing is ever written outside the
 *     target folder.
 *   - No link is followed or made: links in the archive are skipped, and a
 *     link already in the target folder where a folder of the archive
 *     would go stops that entry (KZ_ERR_LINK).
 *   - Zip bombs: struct kz_limits caps the total size, the expansion ratio
 *     of each entry, the number of entries, and the memory the list of
 *     entries' names takes when an archive is opened (KZ_ERR_LIMIT). An archive
 *     inside the archive is just a file: never opened.
 *   - The target's free space is checked first (KZ_ERR_NO_SPACE), and on
 *     FAT32 every file of 4 GiB or more is named before anything starts
 *     (KZ_ERR_TOO_BIG_FOR_FS).
 *   - Names the target file system can't hold (FAT's  < > : " | ? * and
 *     control characters, CON or NUL, trailing dots, too long) are
 *     renamed safely (KZ_NAME_RENAME, the default) or refused.
 *   - Existing files: ask, skip, overwrite or rename (enum kz_existing).
 *   - Each file is written under a temporary name and renamed into place
 *     only when complete and its checksum agrees; on cancel or error the
 *     partial file is deleted.
 *   - At the end the target's volume is synced once (not per file): when
 *     kz_extract says done, every file is on the disk. A sync that fails
 *     is an error (the files may not all be on the disk).
 *   - Files belong to whoever extracts; their mode is 0644 and folders'
 *     0755, whatever the archive says: never set-id, never executable.
 *
 * THREADS: a kz_archive is used by one thread at a time; the callbacks
 * run on the calling thread. The window app runs kz_extract on a worker
 * thread and has its progress callback post to the window.
 *
 * ERRORS: every function returns a status (enum kz_status) and fills in
 * struct kz_result when given one: the status again, the system error
 * behind it (a negative Kovalen error, or 0), and a message for people,
 * naming the entry or file concerned.
 */
#ifndef KONDENSAR_H
#define KONDENSAR_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ---------------------------------------------------------------- results -- */

/* The numbers are stable: the command's exit code is the status (0 done,
 * 1 done with entries skipped, 2 wrong command line, else one of these). */
enum kz_status {
    KZ_OK                  = 0,
    KZ_SKIPPED             = 1,   /* done, but some entries were skipped  */
    KZ_ERR_IO              = 10,  /* reading or writing a file failed     */
    KZ_ERR_NO_MEMORY       = 11,
    KZ_ERR_NOT_FOUND       = 12,  /* no such file, folder or entry        */
    KZ_ERR_ARGUMENT        = 13,  /* the caller asked for something wrong */
    KZ_ERR_FORMAT          = 20,  /* not an archive Kondensar knows       */
    KZ_ERR_CORRUPT         = 21,  /* damaged or cut short                 */
    KZ_ERR_CRC             = 22,  /* an entry's data fails its checksum   */
    KZ_ERR_UNSUPPORTED     = 23,  /* a method or feature not supported    */
    KZ_ERR_ENCRYPTED       = 24,  /* an encrypted entry                   */
    KZ_ERR_UNSAFE_PATH     = 30,  /* absolute, "..", drive letter, ...    */
    KZ_ERR_LINK            = 31,  /* a link: never followed nor created   */
    KZ_ERR_BAD_NAME        = 32,  /* not allowed on the target file system */
    KZ_ERR_NAME_TOO_LONG   = 33,
    KZ_ERR_EXISTS          = 34,  /* the target exists (and was kept)     */
    KZ_ERR_LIMIT           = 40,  /* over a struct kz_limits cap (a bomb?) */
    KZ_ERR_NO_SPACE        = 41,  /* not enough free space on the target  */
    KZ_ERR_TOO_BIG_FOR_FS  = 42,  /* 4 GiB or more on FAT32               */
    KZ_ERR_CANCELLED       = 50,  /* the progress callback said stop      */
};

#define KZ_MESSAGE_MAX 320

struct kz_result {
    int      status;                /* enum kz_status                        */
    int      os_error;              /* the Kovalen error behind it (< 0), or 0 */
    char     message[KZ_MESSAGE_MAX]; /* for people: what, which entry, why  */
    /* What was done (kz_extract, kz_test, kz_create, kz_add). */
    uint64_t files;                 /* files written, tested or added        */
    uint64_t folders;               /* folders made or added                 */
    uint64_t bytes;                 /* their uncompressed bytes              */
    uint64_t skipped;               /* entries left out (warnings say why)   */
    uint64_t renamed;               /* names changed for the file system, or
                                     * because the name existed (rename mode) */
};

/* "unsafe name", "CRC error", ... (never NULL). */
const char *kz_status_name(int status);

/* ---------------------------------------------------------------- entries -- */

enum kz_format {
    KZ_FORMAT_UNKNOWN = 0,
    KZ_FORMAT_ZIP,
    KZ_FORMAT_TAR,
    KZ_FORMAT_TAR_GZ,
    KZ_FORMAT_GZIP,
};
/* "zip", "tar", "tar.gz", "gzip". */
const char *kz_format_name(enum kz_format format);
/* The format a NEW archive gets from its name (".zip", ".tar", ".tar.gz",
 * ".tgz", ".gz"); KZ_FORMAT_UNKNOWN for any other name. */
enum kz_format kz_format_from_name(const char *path);

enum kz_entry_type {
    KZ_ENTRY_FILE = 0,
    KZ_ENTRY_FOLDER,
    KZ_ENTRY_SYMLINK,               /* never created                         */
    KZ_ENTRY_HARDLINK,              /* never created                         */
    KZ_ENTRY_OTHER,                 /* device, FIFO, sparse file: skipped    */
};

/* kz_entry.flags */
#define KZ_ENTRY_ENCRYPTED    (1u << 0)
#define KZ_ENTRY_UNSUPPORTED  (1u << 1)   /* a compression method we lack  */
#define KZ_ENTRY_UNSAFE       (1u << 2)   /* its name is refused (see above) */
#define KZ_ENTRY_UTF8         (1u << 3)   /* zip: the name was UTF-8 (else CP437) */
#define KZ_ENTRY_ZIP64        (1u << 4)

struct kz_entry {
    const char *name;               /* UTF-8, '/'-separated, as the archive
                                     * gives it (CP437 converted; a folder
                                     * without its trailing '/')            */
    const char *link_target;        /* links: the target, else NULL          */
    enum kz_entry_type type;
    uint32_t flags;                 /* KZ_ENTRY_*                            */
    uint64_t size;                  /* uncompressed bytes                    */
    uint64_t compressed;            /* stored bytes (tar: = size; tar.gz and
                                     * gzip: 0, not known per entry)        */
    int64_t  modified;              /* Unix seconds, 0 if unknown            */
    uint32_t mode;                  /* permission bits the archive gives (shown
                                     * only: extraction uses 0644 / 0755)  */
    uint32_t crc32;                 /* zip: the stored CRC-32; else 0        */
    uint16_t method;                /* zip: 0 stored, 8 deflate, ...         */
};

/* ------------------------------------------------------ progress and cancel -- */

enum kz_phase {
    KZ_PHASE_OPEN,                  /* reading the list (tar.gz: unpacking it) */
    KZ_PHASE_CHECK,                 /* checking names, sizes and free space  */
    KZ_PHASE_EXTRACT,
    KZ_PHASE_TEST,
    KZ_PHASE_CREATE,
    KZ_PHASE_VERIFY,                /* testing what was just created         */
};

struct kz_progress {
    enum kz_phase phase;
    const char *current;            /* the entry or file being worked on, or NULL */
    uint64_t done_bytes, total_bytes;   /* total 0: not known */
    uint64_t done_entries, total_entries;
};

enum kz_severity {
    KZ_NOTE,                        /* said, nothing left out (a renamed name) */
    KZ_WARNING,                     /* an entry was skipped                   */
    KZ_PROBLEM,                     /* an entry refused; with skip_problems
                                     * false nothing is extracted          */
};

/* The answer to "this file exists" (KZ_EXISTING_ASK). */
enum kz_answer {
    KZ_ANSWER_SKIP,
    KZ_ANSWER_OVERWRITE,
    KZ_ANSWER_RENAME,               /* "name (2).txt"                        */
    KZ_ANSWER_SKIP_ALL,
    KZ_ANSWER_OVERWRITE_ALL,
    KZ_ANSWER_RENAME_ALL,
    KZ_ANSWER_CANCEL,
};

struct kz_callbacks {
    /* Called often (at least every 256 KiB and at each entry). Return
     * false to cancel: the call ends with KZ_ERR_CANCELLED, the partial
     * file is deleted. NULL: never cancelled. */
    bool (*progress)(const struct kz_progress *progress, void *user);
    /* An entry left out, refused or renamed, and why (status, message);
     * `name` is the entry's name. NULL: not told. */
    void (*report)(enum kz_severity severity, const char *name, int status,
                   const char *message, void *user);
    /* KZ_EXISTING_ASK: `path` (in the target) exists. NULL: skip. */
    enum kz_answer (*ask_existing)(const char *path, const struct kz_entry *entry,
                                   void *user);
    void *user;
};

/* ---------------------------------------------------------------- limits -- */

/* The zip bomb caps. A cap of 0 is "no cap". */
struct kz_limits {
    uint64_t max_total_bytes;       /* all extracted (or tested) data         */
    uint64_t max_entries;
    uint32_t max_ratio;             /* uncompressed : compressed, per entry
                                     * (tar.gz and gzip: for the whole stream) */
    uint64_t ratio_from_bytes;      /* the ratio counts only past this size   */
    /* The entries' names and link targets kept in an open archive's list,
     * in all (audit 14: a 13 MB tar.gz of 64 KiB GNU long names could
     * make the list take gigabytes while it was read). */
    uint64_t max_name_bytes;
};
#define KZ_DEFAULT_MAX_TOTAL     (16ull << 30)   /* 16 GiB                   */
#define KZ_DEFAULT_MAX_ENTRIES   100000u
#define KZ_DEFAULT_MAX_RATIO     1000u           /* deflate's best is ~1032  */
#define KZ_DEFAULT_RATIO_FROM    (1ull << 20)    /* 1 MiB                    */
#define KZ_DEFAULT_MAX_NAME_BYTES (64ull << 20)  /* 64 MiB of names         */
void kz_limits_default(struct kz_limits *limits);

/* ---------------------------------------------------------------- opening -- */

struct kz_open_options {
    struct kz_limits limits;        /* entries, and for tar.gz / gzip the size */
    struct kz_callbacks callbacks;  /* progress while a tar.gz is read        */
};
void kz_open_options_default(struct kz_open_options *options);

typedef struct kz_archive kz_archive;

/* Open the archive at `path` and read its list of entries (a tar.gz is
 * unpacked once for that, without writing anything). options NULL:
 * the defaults. KZ_OK and *out, or an error with *out NULL. */
int kz_open(const char *path, const struct kz_open_options *options, kz_archive **out,
            struct kz_result *result);
/* The same for an archive in memory, which must stay there until
 * kz_close (`name` is used in messages and for a .gz file's name). */
int kz_open_memory(const void *data, size_t size, const char *name,
                   const struct kz_open_options *options, kz_archive **out,
                   struct kz_result *result);
void kz_close(kz_archive *archive);

enum kz_format         kz_archive_format(const kz_archive *archive);
size_t                 kz_entry_count(const kz_archive *archive);
const struct kz_entry *kz_entry_at(const kz_archive *archive, size_t index);
/* The index of the entry called `name` (as kz_entry.name; a leading "./"
 * and a trailing '/' don't matter), or -1. */
long                   kz_find(const kz_archive *archive, const char *name);
/* Is this entry name safe to extract (the rules under SAFETY)? KZ_OK, or
 * KZ_ERR_UNSAFE_PATH with the reason in `why` (may be NULL). The entries
 * of an open archive already say so: KZ_ENTRY_UNSAFE. */
int                    kz_check_name(const char *name, char *why, size_t size);

/* ------------------------------------------------------- testing, reading -- */

/* Read every entry (or the `count` ones in `indices`) and check it: the
 * zip CRC-32s, gzip's checksum and length, the tar structure. Writes
 * nothing. KZ_OK, or the first error (r->message names the entry); the
 * report callback hears about each bad entry and testing goes on. */
int kz_test(kz_archive *archive, const size_t *indices, size_t count,
            const struct kz_limits *limits, const struct kz_callbacks *callbacks,
            struct kz_result *result);

/* One file's contents into memory: at most `capacity` bytes (more:
 * KZ_ERR_LIMIT; a preview reads only the start by passing allow_partial).
 * *length gets the bytes read. Checked like kz_test when read whole. */
int kz_read_entry(kz_archive *archive, size_t index, void *buffer, size_t capacity,
                  bool allow_partial, size_t *length, struct kz_result *result);

/* --------------------------------------------------------------- extracting -- */

enum kz_existing {
    KZ_EXISTING_ASK,                /* callbacks.ask_existing decides         */
    KZ_EXISTING_SKIP,
    KZ_EXISTING_OVERWRITE,          /* replaced only once the new file is whole */
    KZ_EXISTING_RENAME,             /* the new one is "name (2).txt"          */
};

enum kz_name_policy {
    KZ_NAME_RENAME,                 /* change what the file system can't hold:
                                     * bad characters -> '_', "CON" -> "CON_",
                                     * trailing dots and spaces dropped, long
                                     * names shortened (a note each)       */
    KZ_NAME_REFUSE,                 /* such an entry is a KZ_PROBLEM          */
};

struct kz_extract_options {
    enum kz_existing existing;
    enum kz_name_policy names;
    struct kz_limits limits;
    /* false (the default): any refused entry (unsafe name, link in the
     * way, encrypted, bad name) stops the extraction before it starts;
     * true: those are skipped and the rest extracted. */
    bool skip_problems;
    /* Check everything (names, limits, space, FAT32), report, write
     * nothing: what a window shows before asking "Extract?". */
    bool dry_run;
    /* Keep the folders as in the archive (true, the default), or put
     * every file straight into the target ("junk paths"). */
    bool keep_folders;
    struct kz_callbacks callbacks;
};
void kz_extract_options_default(struct kz_extract_options *options);

/* Extract the `count` entries in `indices` (indices NULL: all of them) into
 * the folder `target`, which must exist. A folder entry brings what is in
 * it when selected by itself (as Files' "Extract" of a folder would).
 * KZ_OK, KZ_SKIPPED (some left out: the report callback said which),
 * or an error. */
int kz_extract(kz_archive *archive, const char *target, const size_t *indices, size_t count,
               const struct kz_extract_options *options, struct kz_result *result);

/* ---------------------------------------------------------------- creating -- */

struct kz_create_options {
    enum kz_format format;          /* UNKNOWN: from the archive's name       */
    int  level;                     /* 0 (store) .. 9; 6 by default           */
    bool verify;                    /* test the new archive before it is put
                                     * in place (default true)             */
    bool replace;                   /* an existing archive of that name is
                                     * replaced (else KZ_ERR_EXISTS)       */
    struct kz_callbacks callbacks;
};
void kz_create_options_default(struct kz_create_options *options);

/* Make the archive `path` from files and folders. Each source is stored
 * under its own name ("/home/ana/Trip" -> "Trip/...", relative names
 * only); links inside are skipped with a warning; the archive itself is
 * never taken in. Written to "path.kz-part-PID-N" and renamed into place when
 * complete (and verified) and synced to the disk - so a power cut leaves
 * the old archive or the new one under the name, never a short one; a
 * sync that fails is an error (the old archive stays). On cancel or error
 * nothing is left. A gzip file holds exactly one file. Its mode (K1250):
 * created 0600, then widened to read for group and others only as far as
 * every source allows it - each file's own read bit and x on every folder
 * on the way to it - and, when replacing, the old archive's own mode; a
 * file reachable only by its owner gives an archive only its owner reads
 * (writing beyond the owner is never given). */
int kz_create(const char *path, const char *const *sources, size_t count,
              const struct kz_create_options *options, struct kz_result *result);

/* Add files and folders to an existing zip, tar or tar.gz (a .gz holds
 * one file: KZ_ERR_UNSUPPORTED). An entry of the same name is replaced.
 * The archive is rewritten under a temporary name, synced to the disk and
 * put in place whole, as by kz_create; options->format and replace are
 * not used. A tar's old entries keep their permission bits, and its links
 * stay links; its devices, FIFOs and sparse files can't be written again:
 * each is reported (a warning) and counted in `skipped`, and the add ends
 * KZ_SKIPPED, never a silent KZ_OK (audit 14). New files keep their
 * permission bits in a tar too. The rewritten archive is never more
 * readable than the old one or than the new sources allow (K1250, as
 * for kz_create). */
int kz_add(const char *path, const char *const *sources, size_t count,
           const struct kz_create_options *options, struct kz_result *result);

#endif

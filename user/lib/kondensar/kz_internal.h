/*
 * kz_internal.h - the inside of Kondensar (user/include/kondensar.h is the
 * outside). Not for programs.
 *
 * THE PIECES
 *   kz_common.c       results, limits, strings, the byte SOURCE an archive
 *                     is read from (a file or memory) and the buffered READER
 *   kz_names.c        entry names: UTF-8 and CP437, the safety rules, what
 *                     a file system can hold
 *   kz_codec.c        streams: inflate (miniz's tinfl), gzip members, the
 *                     checking wrapper (size and CRC-32); sinks: a file,
 *                     deflate (miniz's tdefl), gzip
 *   kz_zip.c kz_tar.c the two container formats, read and written
 *   kz_archive.c      open (by content), the walk over entries, test, read
 *   kz_extract.c      the plan (every safety check) and the extraction
 *   kz_create.c       create and add
 *   kz_platform.c     the system calls (tests/host/kondensar_platform.c is
 *                     the same for Linux, for the host tests)
 *   kz_miniz.c        miniz's engines, compiled here
 *
 * STREAMS AND SINKS
 * Everything that reads data is a struct kz_stream (pull: read into a
 * buffer, 0 bytes at the end); everything that writes is a struct
 * kz_sink (push). A zip entry is a range of the archive, maybe inflated,
 * then checked; a tar.gz entry is a piece of the tar stream that comes
 * out of the gzip stream that comes out of the file.
 */
#ifndef KZ_INTERNAL_H
#define KZ_INTERNAL_H

#ifdef KZ_HOST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#else
#include "kovalen.h"
#endif
#include <stdarg.h>
#include "lib/crc32.h"
#include "kondensar.h"

#define KZ_BUFFER       (64u * 1024)       /* reads and writes              */
#define KZ_NAME_MAX     (64u * 1024)       /* the longest entry name kept   */
#define KZ_PAX_MAX      (1u << 20)         /* the biggest pax header read   */
#define KZ_PATH_MAX     256                /* = FILE_PATH_MAX, with the '\0' */
#define KZ_COMPONENT_MAX 255               /* one name, in bytes            */
#define KZ_FAT32_FILE_MAX 0xFFFFFFFFull
#define KZ_PROGRESS_STEP (256u * 1024)

/* ------------------------------------------------------------ results -- */

/* Fill in r (may be NULL) and return status. */
int  kz_fail(struct kz_result *r, int status, int os_error, const char *format, ...)
    __attribute__((format(printf, 4, 5)));
void kz_result_clear(struct kz_result *r);
/* "the disk is full" etc. for a Kovalen (or host) error. */
const char *kz_os_error_name(int os_error);
/* Map a system error to a status: -ENOSPC -> KZ_ERR_NO_SPACE, ... */
int  kz_status_from_os(int os_error);

/* ------------------------------------------------------------ strings -- */

char  *kz_strdup(const char *s);
char  *kz_strndup(const char *s, size_t n);
size_t kz_strlcpy(char *dest, const char *src, size_t size);
size_t kz_strlcat(char *dest, const char *src, size_t size);
bool   kz_ends_with_ci(const char *s, const char *suffix);
bool   kz_equal_ci(const char *a, const char *b);
/* "12.3 MB" */
void   kz_format_size(uint64_t bytes, char *out, size_t size);

/* Little-endian fields. */
static inline uint16_t kz_le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t kz_le32(const uint8_t *p)
{ return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint64_t kz_le64(const uint8_t *p)
{ return (uint64_t)kz_le32(p) | (uint64_t)kz_le32(p + 4) << 32; }
static inline void kz_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void kz_put32(uint8_t *p, uint32_t v)
{ kz_put16(p, (uint16_t)v); kz_put16(p + 2, (uint16_t)(v >> 16)); }
static inline void kz_put64(uint8_t *p, uint64_t v)
{ kz_put32(p, (uint32_t)v); kz_put32(p + 4, (uint32_t)(v >> 32)); }

/* --------------------------------------------------- the platform layer -- */
/* kz_platform.c on Kovalen; every int is 0 or a negative system error. */

struct kzp_stat {
    int      type;                  /* KZP_FILE, KZP_FOLDER, KZP_LINK, KZP_OTHER */
    uint64_t size;
    int64_t  modified;
    uint32_t mode;
};
#define KZP_FILE   1
#define KZP_FOLDER 2
#define KZP_LINK   3
#define KZP_OTHER  4

struct kzp_fs {
    uint64_t free_bytes;
    uint32_t block_size;
    bool     fat32;                 /* 4 GiB per file                        */
    bool     windows_names;         /* FAT, exFAT, NTFS: < > : " | ? * ...   */
    bool     read_only;
};

int     kzp_open_read(const char *path, int *handle, uint64_t *size);
/* The same, but a link at `path` itself is refused, never followed (the
 * files kz_create gathered; audit 14 L6), and only a plain file opens. */
int     kzp_open_read_nofollow(const char *path, int *handle, uint64_t *size);
long    kzp_read_at(int handle, uint64_t offset, void *buffer, size_t size);
/* A new file, which must not exist and is never reached through a link;
 * made private (0600, its owner's alone) in the same step - the caller
 * widens it (K1250). */
int     kzp_create(const char *path, int *handle);
/* Writes all of it, or an error. */
int     kzp_write(int handle, const void *data, size_t size);
int     kzp_seek(int handle, uint64_t offset);
int     kzp_truncate(int handle, uint64_t size);
void    kzp_close(int handle);
int     kzp_lstat(const char *path, struct kzp_stat *out);
int     kzp_mkdir(const char *path);
int     kzp_unlink(const char *path);
/* Rename; a file (or link) called `to` is replaced, never a folder. Where
 * the file system can't replace in one step, the old `to` is first moved
 * aside to a name of its own ("TO.kz-old-PID-N"; an existing file is never
 * deleted to make room). If the new file then can't take its place and the
 * old one can't be put back, the error comes back with the old file's
 * current name in `stranded` (otherwise stranded is ""; it may be NULL).
 * On success the old file moved aside is deleted - unless `kept` is given:
 * then its name is put there ("" if nothing was moved aside) and the
 * caller deletes it, after a kzp_sync: FAT frees a deleted file's
 * clusters in a sector written before the directory's, so deleting it in
 * the same write-back as the renames could leave the name, after a power
 * cut, over clusters already given back. */
int     kzp_rename(const char *from, const char *to, char *stranded, size_t size, char *kept,
                   size_t kept_size);
int     kzp_chmod(const char *path, uint32_t mode);
/* Make sure what was written to the file system `path` is on (a file or a
 * folder there) has reached the disk: 0, or an error when it did not all
 * arrive. Kovalen syncs the whole volume (fs_sync_path); called before a
 * new archive takes its name and once at the end of an extraction. */
int     kzp_sync(const char *path);
/* fsync: the one open file `handle` (its data and what describes it) on
 * the disk - Kovalen's file_sync, no whole-volume sync: what extraction
 * calls for every file before it takes its name. 0 or an error. */
int     kzp_file_sync(int handle);
/* The same for a folder: its entries (what a rename changed). */
int     kzp_sync_folder(const char *path);
int     kzp_fs_info(const char *path, struct kzp_fs *out);
/* Folder listing: open, next (1 and a name and type, 0 at the end), close. */
int     kzp_dir_open(const char *path, int *handle);
int     kzp_dir_next(int handle, char *name, size_t size, int *type);
void    kzp_dir_close(int handle);
/* The working folder (for making a relative path absolute). */
int     kzp_getcwd(char *out, size_t size);
int64_t kzp_now(void);
uint64_t kzp_pid(void);
/* No such file: the error kzp_* return for it. */
bool    kzp_is_not_found(int os_error);
bool    kzp_is_exists(int os_error);

/* ------------------------------------------------------ sources, readers -- */

/* Where an archive's bytes come from: a file or memory. */
struct kz_source {
    int            handle;          /* -1 for memory                         */
    const uint8_t *memory;
    uint64_t       size;
    const char    *name;            /* for messages                          */
};
/* Read exactly `size` bytes at `offset` (KZ_ERR_CORRUPT past the end). */
int kz_source_read(struct kz_source *s, uint64_t offset, void *buffer, size_t size,
                   struct kz_result *r);

/* A buffered reader over [start, end) of a source. */
struct kz_reader {
    struct kz_source *source;
    uint64_t pos;                   /* the next byte to fetch from the source */
    uint64_t end;
    uint8_t *buffer;
    size_t   head, tail;            /* buffered bytes: buffer[head..tail)    */
    uint64_t consumed;              /* bytes handed out so far               */
};
int  kz_reader_init(struct kz_reader *rd, struct kz_source *s, uint64_t start, uint64_t length,
                    struct kz_result *r);
void kz_reader_free(struct kz_reader *rd);
/* Buffered bytes (filling when empty); *size 0 at the end. */
int  kz_reader_peek(struct kz_reader *rd, const uint8_t **data, size_t *size, struct kz_result *r);
void kz_reader_consume(struct kz_reader *rd, size_t n);
/* Exactly `size` bytes, or KZ_ERR_CORRUPT ("cut short"). */
int  kz_reader_read_exact(struct kz_reader *rd, void *buffer, size_t size, struct kz_result *r);

/* ------------------------------------------------------------ streams -- */

struct kz_stream {
    /* Up to `size` bytes; *got 0 only at the end. */
    int (*read)(struct kz_stream *s, void *buffer, size_t size, size_t *got,
                struct kz_result *r);
};
static inline int kz_stream_read(struct kz_stream *s, void *buffer, size_t size, size_t *got,
                                 struct kz_result *r)
{ return s->read(s, buffer, size, got, r); }
/* Exactly `size` bytes; at_end (may be NULL) is set when the stream ended
 * before the first byte (then KZ_OK). Ending midway: KZ_ERR_CORRUPT. */
int kz_stream_read_exact(struct kz_stream *s, void *buffer, size_t size, bool *at_end,
                         struct kz_result *r);
/* Read and drop `n` bytes. */
int kz_stream_skip(struct kz_stream *s, uint64_t n, struct kz_result *r);

/* The raw bytes of a reader. */
struct kz_raw_stream {
    struct kz_stream base;
    struct kz_reader *reader;
};
void kz_raw_stream_init(struct kz_raw_stream *s, struct kz_reader *reader);

/* Inflate (raw DEFLATE) from a reader. */
struct kz_inflate;
struct kz_inflate *kz_inflate_new(struct kz_reader *in);
void kz_inflate_free(struct kz_inflate *z);
struct kz_stream *kz_inflate_stream(struct kz_inflate *z);

/* gzip members from a reader, one after another; checks each member's
 * CRC-32 and length. Counts what it read and made, for the ratio cap. */
struct kz_gzip_in;
struct kz_gzip_in *kz_gzip_in_new(struct kz_reader *in, const struct kz_limits *limits,
                                  const char *what);
void kz_gzip_in_free(struct kz_gzip_in *g);
struct kz_stream *kz_gzip_in_stream(struct kz_gzip_in *g);
/* The first member's header: its file name (NULL if none) and time. */
const char *kz_gzip_in_name(struct kz_gzip_in *g);
int64_t     kz_gzip_in_mtime(struct kz_gzip_in *g);
/* Parse the gzip header at the reader's position (the first one). */
int kz_gzip_in_start(struct kz_gzip_in *g, struct kz_result *r);

/* A stream that checks what passes: no more and no less than `size`
 * bytes, and (if have_crc) the CRC-32. Counts toward *total, capped by
 * total_cap (0: none). */
struct kz_checked {
    struct kz_stream base;
    struct kz_stream *inner;
    uint64_t size, done;
    uint32_t crc, expected_crc;
    bool     have_crc;
    const char *name;
    uint64_t *total, total_cap;
};
void kz_checked_init(struct kz_checked *c, struct kz_stream *inner, uint64_t size,
                     bool have_crc, uint32_t crc, const char *name);

/* ------------------------------------------------------------- sinks -- */

struct kz_sink {
    int (*write)(struct kz_sink *s, const void *data, size_t size, struct kz_result *r);
};
static inline int kz_sink_write(struct kz_sink *s, const void *data, size_t size,
                                struct kz_result *r)
{ return s->write(s, data, size, r); }

/* A file, buffered; knows its offset and can go back (zip headers). */
struct kz_file_sink {
    struct kz_sink base;
    int handle;
    uint64_t offset;                /* where the next byte goes              */
    uint8_t *buffer;
    size_t   used;
    const char *name;
};
int  kz_file_sink_init(struct kz_file_sink *f, int handle, const char *name, struct kz_result *r);
int  kz_file_sink_flush(struct kz_file_sink *f, struct kz_result *r);
/* Write `size` bytes at `offset` (before the current end) and come back. */
int  kz_file_sink_patch(struct kz_file_sink *f, uint64_t offset, const void *data, size_t size,
                        struct kz_result *r);
/* Throw away everything from `offset` on. */
int  kz_file_sink_cut(struct kz_file_sink *f, uint64_t offset, struct kz_result *r);
void kz_file_sink_free(struct kz_file_sink *f);

/* Raw DEFLATE into another sink. level 1..9. finish() flushes the end. */
struct kz_deflate;
struct kz_deflate *kz_deflate_new(struct kz_sink *out, int level);
struct kz_sink    *kz_deflate_sink(struct kz_deflate *d);
int   kz_deflate_finish(struct kz_deflate *d, struct kz_result *r);
uint64_t kz_deflate_out_bytes(const struct kz_deflate *d);
void  kz_deflate_free(struct kz_deflate *d);

/* A gzip member around DEFLATE: header (name, time), data, trailer. */
struct kz_gzip_out;
struct kz_gzip_out *kz_gzip_out_new(struct kz_sink *out, int level, const char *name,
                                    int64_t mtime, struct kz_result *r);
struct kz_sink     *kz_gzip_out_sink(struct kz_gzip_out *g);
int   kz_gzip_out_finish(struct kz_gzip_out *g, struct kz_result *r);
void  kz_gzip_out_free(struct kz_gzip_out *g);

/* ------------------------------------------------------------- names -- */

/* An archive's raw name bytes as UTF-8: invalid sequences are read as
 * Latin-1 (tar) - or the whole name as CP437 (zip without the UTF-8 flag). */
char *kz_name_from_utf8(const uint8_t *raw, size_t length);
char *kz_name_from_cp437(const uint8_t *raw, size_t length);
/* Is the name safe? KZ_OK or KZ_ERR_UNSAFE_PATH with the reason. A name
 * that is only "." or "./" is the archive's top folder: *top set. */
int   kz_name_check(const char *name, bool *top, char *why, size_t size);
/* The safe relative path for a checked name ('/'-separated, no ".",
 * no empty parts, "\" as a separator). */
char *kz_name_clean(const char *name);
/* Make one name fit a file system (fs NULL: Kovalen's own rules: no
 * control characters, at most KZ_COMPONENT_MAX bytes). Writes the
 * result to out and sets *changed (with the reason in *why) if it had to
 * change it. KZ_OK, or KZ_ERR_NO_MEMORY / KZ_ERR_NAME_TOO_LONG (out too
 * small) - never a name that skipped the rules: out is "" then. */
int   kz_name_fit(const char *component, const struct kzp_fs *fs, char *out, size_t size,
                  bool *changed, const char **why);

/* ------------------------------------------------------------ archives -- */

struct kz_entry_x {                 /* an entry, with what only we need      */
    struct kz_entry pub;
    uint64_t data_offset;           /* zip: the local header; tar: the data  */
    uint32_t zip_flags;             /* zip general purpose flags             */
    char     unsafe_why[96];        /* why the name is refused, if it is     */
};

struct kz_archive {
    enum kz_format format;
    struct kz_source source;
    char  *name;                    /* the path, for messages                */
    struct kz_entry_x *entries;
    size_t count, capacity;
    struct kz_open_options options;
    /* gzip: the stream's total size (from the scan at open). */
    uint64_t gzip_size;
    /* The bytes of names and link targets the list keeps (limits'
     * max_name_bytes). */
    uint64_t name_bytes;
};

int  kz_archive_add_entry(struct kz_archive *a, struct kz_entry_x **out, struct kz_result *r);
/* Count an entry's name (and link target, or NULL) against the list's
 * max_name_bytes: KZ_OK, or KZ_ERR_LIMIT before it is kept. */
int  kz_archive_count_names(struct kz_archive *a, const char *name, const char *link,
                            struct kz_result *r);

/* The walk: every selected entry in archive order, each with a stream of
 * its data (files only; NULL for the others). The visitor may read all,
 * some or none of it. selected NULL: all. A visitor's non-OK status stops
 * the walk. */
typedef int (*kz_visit_fn)(struct kz_archive *a, size_t index, struct kz_stream *data,
                           void *context, struct kz_result *r);
int kz_walk(struct kz_archive *a, const bool *selected, const struct kz_limits *limits,
            uint64_t *total_out, kz_visit_fn visit, void *context, struct kz_result *r);

/* The selected entries (indices NULL: all); a folder brings its insides. */
bool *kz_select(struct kz_archive *a, const size_t *indices, size_t count, struct kz_result *r);
/* The caps, on the sizes the archive gives (before unpacking anything). */
int   kz_check_limits(struct kz_archive *a, const bool *selected, const struct kz_limits *lim,
                      struct kz_result *r);

/* Format readers. */
int  kz_zip_probe(struct kz_source *s, struct kz_result *r);  /* KZ_OK: it is a zip */
int  kz_zip_read_index(struct kz_archive *a, struct kz_result *r);
/* One entry's data: inflated if need be, and checked (size, CRC-32). */
struct kz_zip_io;
struct kz_zip_io *kz_zip_open_entry(struct kz_archive *a, size_t index, struct kz_result *r);
struct kz_stream *kz_zip_io_stream(struct kz_zip_io *io);
void kz_zip_close_entry(struct kz_zip_io *io);
/* A tar walk over a stream: on_entry for each entry (data = its bytes). */
typedef int (*kz_tar_fn)(void *context, struct kz_entry_x *entry, struct kz_stream *data,
                         struct kz_result *r);
int  kz_tar_walk(struct kz_stream *in, const char *archive_name, kz_tar_fn on_entry,
                 void *context, struct kz_result *r);
bool kz_tar_header_valid(const uint8_t block[512]);

/* Format writers. */
struct kz_zip_writer;
struct kz_zip_writer *kz_zip_writer_new(struct kz_file_sink *out, int level);
/* A file (data from `in`, about `size` bytes: it decides ZIP64) or a
 * folder (in NULL). tick() after each piece; false cancels. */
int  kz_zip_writer_add(struct kz_zip_writer *w, const char *name, bool folder, uint64_t size,
                       int64_t mtime, struct kz_stream *in,
                       bool (*tick)(uint64_t bytes, void *context), void *context,
                       uint32_t *crc_out, struct kz_result *r);
/* Copy an existing entry of another zip as it is (kz_add). */
int  kz_zip_writer_copy(struct kz_zip_writer *w, struct kz_archive *from, size_t index,
                        struct kz_result *r);
int  kz_zip_writer_finish(struct kz_zip_writer *w, struct kz_result *r);
void kz_zip_writer_free(struct kz_zip_writer *w);

int  kz_tar_write_header(struct kz_sink *out, const char *name, bool folder, uint64_t size,
                         int64_t mtime, struct kz_result *r);
/* One tar header of any kind Kondensar writes: a file ('0'), a folder
 * ('5'), a hard link ('1') or a symbolic link ('2', link = its target),
 * with its permission bits (mode & 07777; 0: 0644, folders 0755, links
 * 0777). Long names and targets and big sizes go in a pax header first. */
struct kz_tar_out {
    const char *name;
    char        type;
    uint64_t    size;                   /* files only                    */
    int64_t     mtime;
    uint32_t    mode;
    const char *link;                   /* '1' and '2' only              */
};
int  kz_tar_write_entry(struct kz_sink *out, const struct kz_tar_out *e, struct kz_result *r);
int  kz_tar_write_padding(struct kz_sink *out, uint64_t size, struct kz_result *r);
int  kz_tar_write_end(struct kz_sink *out, uint64_t written, struct kz_result *r);

/* Progress helper: calls the callback; false: cancelled. */
bool kz_tick(const struct kz_callbacks *cb, enum kz_phase phase, const char *current,
             uint64_t done_bytes, uint64_t total_bytes, uint64_t done_entries,
             uint64_t total_entries);
void kz_report(const struct kz_callbacks *cb, enum kz_severity severity, const char *name,
               int status, const char *format, ...) __attribute__((format(printf, 5, 6)));

#endif

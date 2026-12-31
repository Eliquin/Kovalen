/*
 * apppackage.h - judging an app package, NAME.kapp, before anything of
 * it is unpacked: what the installer (`install`, Kondensar's program,
 * user/programs/kondensar/install.c) refuses, and what the install window
 * (`settings --install-app`, user/programs/settings/page_install.c) shows
 * - the same rules, in one place (user/lib/apppackage.c).
 *
 * WHAT A PACKAGE MAY HOLD
 *   - a zip (its central directory names every entry before a byte is
 *     unpacked);
 *   - files and folders only: a link, a device, an encrypted entry, a
 *     compression method Kondensar lacks - refused;
 *   - names Kondensar's safety rules accept (nothing absolute, no "..",
 *     no drive letter, no '\'), no control characters, each name once,
 *     paths of at most KAPP_PATH_MAX bytes, at most KAPP_DEPTH_MAX
 *     folders deep;
 *   - at most KAPP_MAX_FILES entries and KAPP_MAX_BYTES of data;
 *   - app.conf at the top, valid (appconf.h), its program and icon files
 *     in the package.
 * The entries' CRCs and the zip bomb limits are checked when it is
 * tested and unpacked (kz_test, kz_extract with kapp_limits).
 */
#ifndef APPPACKAGE_H
#define APPPACKAGE_H

#include "kondensar.h"
#include "appconf.h"

#define KAPP_MAX_FILES    4096
#define KAPP_MAX_BYTES    (256ull << 20)
#define KAPP_PATH_MAX     255
#define KAPP_DEPTH_MAX    8

/* Judge an open package: 0 and its app.conf, data bytes and file count;
 * -1 with `why`. Its program is read whole and its CRC checked, so a
 * damaged package is refused here ("the package is damaged: ..."), not
 * only by the installer's own kz_test later (audit 14). */
int  kapp_check(kz_archive *archive, struct appconf *conf, uint64_t *bytes_out,
                size_t *files_out, char *why, size_t why_size);
/* Kondensar's limits for a package (kz_open, kz_test, kz_extract). */
void kapp_limits(struct kz_limits *l);
/* Open `path` as a package and judge it (kz_open + kapp_check): 0 and
 * the open archive (kz_close it), or -1 with `why` - and *not_found true
 * when the file itself couldn't be read (rather than refused). */
int  kapp_open(const char *path, kz_archive **archive_out, struct appconf *conf,
               uint64_t *bytes_out, size_t *files_out, char *why, size_t why_size,
               bool *not_found);
/*
 * A PACKAGE HELD IN MEMORY (K487). Shown to the person and installed by
 * root, a package must be the same bytes both times: a program that can
 * write the file could change it between the two reads. So each side
 * reads it once, whole, into its own memory (kapp_image_load), takes its
 * SHA-256 there, and judges and unpacks those very bytes
 * (kapp_image_open). The root dialog shows the app's name and version
 * from its image and hands the kernel the SHA-256 and the name; the
 * installer, as root, loads its own image and refuses one whose SHA-256
 * or name differ. At most KAPP_PACKAGE_MAX bytes.
 */
#define KAPP_PACKAGE_MAX  (KAPP_MAX_BYTES + (uint64_t)KAPP_MAX_FILES * 1024 + (1u << 20))
#define KAPP_SHA256_HEX   64
struct kapp_image {
    void    *data;                      /* the file's bytes (memory_map)    */
    size_t   size;
    uint8_t  sha256[32];
};
/* 0, or -1 with `why` (*not_found: the file itself couldn't be read, not
 * refused). The image is empty (data NULL) after a failure. */
int  kapp_image_load(const char *path, struct kapp_image *image, char *why, size_t why_size,
                     bool *not_found);
/* kapp_open on the image's bytes (which must stay until kz_close). */
int  kapp_image_open(const struct kapp_image *image, const char *name, kz_archive **archive_out,
                     struct appconf *conf, uint64_t *bytes_out, size_t *files_out, char *why,
                     size_t why_size);
void kapp_image_free(struct kapp_image *image);
/* The SHA-256 as 64 lowercase hex digits and a '\0'; and back (false
 * for anything else: upper case, a wrong length). */
void kapp_sha256_hex(const uint8_t sha256[32], char out[KAPP_SHA256_HEX + 1]);
bool kapp_sha256_parse(const char *hex, uint8_t out[32]);

/* Read and check an app.conf file: 0, -EINVAL (why says), or the error. */
int  kapp_read_conf(const char *path, struct appconf *conf, char *why, size_t why_size);
/* The version of the installed app NAME ("" if it isn't installed, or
 * its app.conf can't be read). */
void kapp_installed_version(const char *name, char *out, size_t size);

#endif

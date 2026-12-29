/*
 * apppackage.c - judging an app package (apppackage.h): the installer's
 * rules, shared with the install window.
 */
#include "kovalen.h"
#include "kondensar.h"
#include "appconf.h"
#include "security.h"
#include "apppackage.h"
#include "abi/program.h"
#include "lib/sha256.h"

static int interface_check(kz_archive *archive, size_t program, const struct appconf *conf,
                           char *why, size_t why_size);

int kapp_check(kz_archive *archive, struct appconf *conf, uint64_t *bytes_out,
               size_t *files_out, char *why, size_t why_size)
{
    if (kz_archive_format(archive) != KZ_FORMAT_ZIP) {
        snprintf(why, why_size, "not a .kapp: a .kapp is a zip, this is a %s",
                 kz_format_name(kz_archive_format(archive)));
        return -1;
    }
    size_t count = kz_entry_count(archive);
    if (count > KAPP_MAX_FILES) {
        snprintf(why, why_size, "more than %d entries", KAPP_MAX_FILES);
        return -1;
    }
    uint64_t bytes = 0;
    size_t files = 0;
    long conf_index = -1;
    for (size_t i = 0; i < count; i++) {
        const struct kz_entry *e = kz_entry_at(archive, i);
        const char *name = e->name;
        if (e->type != KZ_ENTRY_FILE && e->type != KZ_ENTRY_FOLDER) {
            snprintf(why, why_size, "%s is a link or a special file: an app holds only files "
                     "and folders", name);
            return -1;
        }
        if (e->flags & (KZ_ENTRY_ENCRYPTED | KZ_ENTRY_UNSUPPORTED | KZ_ENTRY_UNSAFE)) {
            snprintf(why, why_size, "%s is %s", name,
                     (e->flags & KZ_ENTRY_UNSAFE) ? "an unsafe name (outside the app's folder)"
                     : (e->flags & KZ_ENTRY_ENCRYPTED) ? "encrypted"
                     : "packed in a way Kondensar can't read");
            return -1;
        }
        char reason[96];
        if (kz_check_name(name, reason, sizeof reason) != KZ_OK) {
            snprintf(why, why_size, "%s: %s", name, reason);
            return -1;
        }
        size_t length = strlen(name);
        int depth = 1;
        for (size_t k = 0; k < length; k++) {
            unsigned char c = (unsigned char)name[k];
            if (c < 0x20 || c == 0x7f || c == '\\') {
                snprintf(why, why_size, "an entry's name holds a control character");
                return -1;
            }
            depth += c == '/';
        }
        if (length == 0 || length > KAPP_PATH_MAX || depth > KAPP_DEPTH_MAX) {
            snprintf(why, why_size, "%s: a name too long or too deep", name);
            return -1;
        }
        for (size_t j = 0; j < i; j++)
            if (strcmp(kz_entry_at(archive, j)->name, name) == 0) {
                snprintf(why, why_size, "%s is in the package twice", name);
                return -1;
            }
        if (e->type == KZ_ENTRY_FILE) {
            files++;
            bytes += e->size;
            if (bytes > KAPP_MAX_BYTES) {
                snprintf(why, why_size, "more than %llu MiB of files",
                         (unsigned long long)(KAPP_MAX_BYTES >> 20));
                return -1;
            }
            if (strcmp(name, "app.conf") == 0)
                conf_index = (long)i;
        }
    }
    if (conf_index < 0) {
        snprintf(why, why_size, "no app.conf at the top of the package");
        return -1;
    }
    static char text[APPCONF_MAX + 1];
    size_t length = 0;
    struct kz_result r;
    if (kz_entry_at(archive, (size_t)conf_index)->size > APPCONF_MAX ||
        kz_read_entry(archive, (size_t)conf_index, text, APPCONF_MAX, false, &length, &r) !=
            KZ_OK) {
        snprintf(why, why_size, "app.conf can't be read (or is over %d bytes)", APPCONF_MAX);
        return -1;
    }
    if (appconf_parse(text, length, conf, why, why_size) < 0)
        return -1;
    long program = kz_find(archive, conf->program);
    if (program < 0 || kz_entry_at(archive, (size_t)program)->type != KZ_ENTRY_FILE) {
        snprintf(why, why_size, "its program %s is not in the package", conf->program);
        return -1;
    }
    if (interface_check(archive, (size_t)program, conf, why, why_size) < 0)
        return -1;
    if (conf->icon[0] != '\0') {
        long icon = kz_find(archive, conf->icon);
        if (icon < 0 || kz_entry_at(archive, (size_t)icon)->type != KZ_ENTRY_FILE) {
            snprintf(why, why_size, "its icon %s is not in the package", conf->icon);
            return -1;
        }
    }
    *bytes_out = bytes;
    *files_out = files;
    return 0;
}

/* The ABI number in an ELF program's Kovalen mark (abi/program.h), from
 * the first n bytes of the file; 0 if there is none. *minor gets the
 * minor note's M from the same segment (0 without one: K889). *need gets
 * how many bytes from the start would hold all the notes, when n is too
 * few (the user library's linker script puts the note after .rodata,
 * musl's crt1 at the start). */
static uint32_t mark_abi(const uint8_t *f, size_t n, uint64_t *need, uint32_t *minor)
{
    *need = 0;
    *minor = 0;
    if (n < 64 || memcmp(f, "\x7f" "ELF", 4) != 0 || f[4] != 2 || f[5] != 1)
        return 0;
    uint64_t phoff;
    uint16_t phentsize, phnum;
    memcpy(&phoff, f + 32, 8);
    memcpy(&phentsize, f + 54, 2);
    memcpy(&phnum, f + 56, 2);
    if (phentsize < 56)
        return 0;
    for (uint16_t i = 0; i < phnum; i++) {
        uint64_t at = phoff + (uint64_t)i * phentsize;
        if (at > n || n - at < 56)
            return 0;
        uint32_t type;
        uint64_t offset, size;
        memcpy(&type, f + at, 4);
        memcpy(&offset, f + at + 8, 8);
        memcpy(&size, f + at + 32, 8);
        if (type != 4 /* PT_NOTE */)
            continue;
        if (offset > n || size > n - offset) {
            if (offset + size > *need && offset + size >= offset)
                *need = offset + size;
            continue;
        }
        /* Each note: namesz, descsz, type, the name and the description,
         * each padded to 4 bytes. The whole segment: the minor note may
         * come before or after the mark. */
        uint32_t abi = 0, m = 0;
        for (uint64_t p = offset; p + 12 <= offset + size;) {
            uint32_t h[3];
            memcpy(h, f + p, 12);
            uint64_t name_end = p + 12 + (((uint64_t)h[0] + 3u) & ~3ull);
            uint64_t next = name_end + (((uint64_t)h[1] + 3u) & ~3ull);
            if (next > offset + size)
                break;
            bool ours = h[0] == KOVALEN_NOTE_NAME_SIZE && h[1] == 4 &&
                        memcmp(f + p + 12, KOVALEN_NOTE_NAME, KOVALEN_NOTE_NAME_SIZE) == 0;
            if (ours && h[2] == KOVALEN_NOTE_PROGRAM && abi == 0)
                memcpy(&abi, f + name_end, 4);
            else if (ours && h[2] == KOVALEN_NOTE_MINOR)
                memcpy(&m, f + name_end, 4);
            p = next;
        }
        if (abi != 0) {
            *minor = m;
            return abi;
        }
    }
    return 0;
}

/* The app interface (docs/APPS-SDK.md section 1): what app.conf says it
 * needs and what its program was built for, against what this system
 * runs (KOVALEN_NOTE_ABI_MIN..KOVALEN_NOTE_ABI). Said before anything is
 * unpacked, in words, rather than a program that will not start. */
static int interface_check(kz_archive *archive, size_t program, const struct appconf *conf,
                           char *why, size_t why_size)
{
    static uint8_t head[64 * 1024];
    size_t length = 0;
    struct kz_result r;
    if (kz_read_entry(archive, program, head, sizeof head, true, &length, &r) != KZ_OK)
        return 0;       /* damaged: the installer's whole check (kz_test), which
                         * always comes before unpacking, refuses it and says
                         * exactly what is wrong */
    uint64_t need = 0;
    uint32_t minor = 0;
    uint32_t built = mark_abi(head, length, &need, &minor);
    if (built == 0 && need > length && need <= kz_entry_at(archive, program)->size &&
        need <= KAPP_MAX_BYTES) {
        /* The note is further in: read up to its end. */
        uint8_t *more = malloc((size_t)need);
        if (more == NULL) {
            snprintf(why, why_size, "no memory to read its program");
            return -1;
        }
        size_t got = 0;
        int status = kz_read_entry(archive, program, more, (size_t)need, true, &got, &r);
        if (status == KZ_OK) {
            uint64_t again;
            built = mark_abi(more, got, &again, &minor);
        }
        free(more);
        if (status != KZ_OK)
            return 0;   /* damaged: as above */
    }
    if (built == 0) {
        /* A damaged program may well read as one without a mark (a
         * changed byte in deflated data need not be a read error): its
         * CRC decides. Damaged: the installer's whole check refuses it
         * and says exactly what is wrong. */
        struct kz_limits l;
        kapp_limits(&l);
        if (kz_test(archive, &program, 1, &l, NULL, &r) != KZ_OK)
            return 0;
        snprintf(why, why_size, "its program %s is not a Kovalen program (no Kovalen mark)",
                 conf->program);
        return -1;
    }
    uint32_t needs = conf->requires;
    if (built > needs) {
        snprintf(why, why_size, "its program is built for app interface %u, but app.conf says "
                 "requires = %u: the package is not consistent", (unsigned)built,
                 conf->requires);
        return -1;
    }
    if (needs > KOVALEN_NOTE_ABI) {
        snprintf(why, why_size, "it needs Kovalen's app interface %u, and this Kovalen has %u: "
                 "update Kovalen first", (unsigned)needs, (unsigned)KOVALEN_NOTE_ABI);
        return -1;
    }
    if (built == KOVALEN_NOTE_ABI && minor > KOVALEN_NOTE_ABI_MINOR) {
        snprintf(why, why_size, "it is built for app interface %u.%u, and this Kovalen has "
                 "%u.%u: update Kovalen first", (unsigned)built, (unsigned)minor,
                 (unsigned)KOVALEN_NOTE_ABI, (unsigned)KOVALEN_NOTE_ABI_MINOR);
        return -1;
    }
    if (needs < KOVALEN_NOTE_ABI_MIN) {
        snprintf(why, why_size, "it is built for app interface %u, which this Kovalen no longer "
                 "runs (%u is the oldest): get a newer version of the app", (unsigned)needs,
                 (unsigned)KOVALEN_NOTE_ABI_MIN);
        return -1;
    }
    return 0;
}

void kapp_limits(struct kz_limits *l)
{
    kz_limits_default(l);
    l->max_total_bytes = KAPP_MAX_BYTES;
    l->max_entries = KAPP_MAX_FILES;
}

int kapp_open(const char *path, kz_archive **archive_out, struct appconf *conf,
              uint64_t *bytes_out, size_t *files_out, char *why, size_t why_size,
              bool *not_found)
{
    *archive_out = NULL;
    *not_found = false;
    struct kz_open_options open_options;
    kz_open_options_default(&open_options);
    kapp_limits(&open_options.limits);
    kz_archive *archive;
    struct kz_result r;
    if (kz_open(path, &open_options, &archive, &r) != KZ_OK) {
        snprintf(why, why_size, "%s", r.message);
        *not_found = r.status == KZ_ERR_NOT_FOUND || r.status == KZ_ERR_IO;
        return -1;
    }
    if (kapp_check(archive, conf, bytes_out, files_out, why, why_size) < 0) {
        kz_close(archive);
        return -1;
    }
    *archive_out = archive;
    return 0;
}

/* ------------------------------------------- a package in memory (K487) -- */

int kapp_image_load(const char *path, struct kapp_image *image, char *why, size_t why_size,
                    bool *not_found)
{
    memset(image, 0, sizeof *image);
    *not_found = false;
    int h = file_open(path, FILE_READ);
    if (h < 0) {
        snprintf(why, why_size, "%s", error_name(h));
        *not_found = true;
        return -1;
    }
    struct file_info info;
    int err = file_fstat(h, &info);
    if (err < 0 || info.type != FILE_TYPE_FILE) {
        snprintf(why, why_size, "%s", err < 0 ? error_name(err) : "not a plain file");
        *not_found = err < 0;
        handle_close(h);
        return -1;
    }
    if (info.size == 0 || info.size > KAPP_PACKAGE_MAX) {
        snprintf(why, why_size, "%s", info.size == 0 ? "the file is empty"
                                                     : "the file is bigger than any package can be");
        handle_close(h);
        return -1;
    }
    size_t size = (size_t)info.size;
    /* One byte more than it said: a file that grows while it is read is
     * seen, never taken cut. */
    uint8_t *data = memory_map(size + 1, &err);
    if (data == NULL) {
        snprintf(why, why_size, "no memory for it (%s)", error_name(err));
        handle_close(h);
        return -1;
    }
    size_t got = 0;
    long n = 0;
    while (got < size + 1 && (n = file_read(h, data + got, size + 1 - got)) > 0)
        got += (size_t)n;
    handle_close(h);
    if (n < 0 || got != size) {
        snprintf(why, why_size, "%s",
                 n < 0 ? error_name((int)n) : "the file changed while it was read");
        *not_found = n < 0;
        memory_unmap(data);
        return -1;
    }
    image->data = data;
    image->size = size;
    sha256(data, size, image->sha256);
    return 0;
}

int kapp_image_open(const struct kapp_image *image, const char *name, kz_archive **archive_out,
                    struct appconf *conf, uint64_t *bytes_out, size_t *files_out, char *why,
                    size_t why_size)
{
    *archive_out = NULL;
    struct kz_open_options open_options;
    kz_open_options_default(&open_options);
    kapp_limits(&open_options.limits);
    kz_archive *archive;
    struct kz_result r;
    if (image->data == NULL ||
        kz_open_memory(image->data, image->size, name, &open_options, &archive, &r) != KZ_OK) {
        snprintf(why, why_size, "%s", image->data == NULL ? "nothing was read" : r.message);
        return -1;
    }
    if (kapp_check(archive, conf, bytes_out, files_out, why, why_size) < 0) {
        kz_close(archive);
        return -1;
    }
    *archive_out = archive;
    return 0;
}

void kapp_image_free(struct kapp_image *image)
{
    if (image->data != NULL)
        memory_unmap(image->data);
    memset(image, 0, sizeof *image);
}

void kapp_sha256_hex(const uint8_t sha256[32], char out[KAPP_SHA256_HEX + 1])
{
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[2 * i] = digits[sha256[i] >> 4];
        out[2 * i + 1] = digits[sha256[i] & 15];
    }
    out[KAPP_SHA256_HEX] = '\0';
}

static int lower_hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

bool kapp_sha256_parse(const char *hex, uint8_t out[32])
{
    if (hex == NULL || strlen(hex) != KAPP_SHA256_HEX)
        return false;
    for (int i = 0; i < 32; i++) {
        int high = lower_hex(hex[2 * i]), low = lower_hex(hex[2 * i + 1]);
        if (high < 0 || low < 0)
            return false;
        out[i] = (uint8_t)(high << 4 | low);
    }
    return true;
}

int kapp_read_conf(const char *path, struct appconf *conf, char *why, size_t why_size)
{
    static char text[APPCONF_MAX + 1];
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return h;
    long n = file_read(h, text, sizeof text);
    handle_close(h);
    if (n < 0)
        return (int)n;
    if ((size_t)n > APPCONF_MAX)
        return -EFBIG;
    return appconf_parse(text, (size_t)n, conf, why, why_size) < 0 ? -EINVAL : 0;
}

void kapp_installed_version(const char *name, char *out, size_t size)
{
    out[0] = '\0';
    static struct security_app list[64];
    long n = security_apps(list, 64);
    for (long i = 0; i < n && i < 64; i++) {
        if (strcmp(list[i].name, name) != 0)
            continue;
        char path[FILE_PATH_MAX];
        snprintf(path, sizeof path, "%s/app.conf", list[i].path);
        struct appconf conf;
        if (kapp_read_conf(path, &conf, NULL, 0) == 0)
            snprintf(out, size, "%s", conf.version);
    }
}

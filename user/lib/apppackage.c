/*
 * apppackage.c - judging an app package (apppackage.h): the installer's
 * rules, shared with the install window.
 */
#include "kovalen.h"
#include "kondensar.h"
#include "appconf.h"
#include "security.h"
#include "apppackage.h"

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

/*
 * main.c - diskk's loop (diskk.h says what it is).
 *
 * Attach as the disk service; then forever: read the volume list, mount
 * each volume that waits as its rule says, and wait until the volumes
 * change. A volume is looked at once per plug-in (its `plug` number): a
 * volume the kernel couldn't mount is not tried again and again, and one
 * a person unmounted stays so (the kernel marks it ejected anyway).
 */
#include "diskk.h"

#define LIST_MAX      32
#define DEFAULTS_PATH "/res/defaults/disks.conf"
#define DONE_MAX      64

static uint64_t done[DONE_MAX];         /* plug numbers already looked at */
static size_t done_count;

static bool is_done(uint64_t plug)
{
    for (size_t i = 0; i < done_count; i++)
        if (done[i] == plug)
            return true;
    return false;
}

/* Keep only the plugs still in the list, then add this one. */
static void mark_done(uint64_t plug, const struct volume_device *list, size_t count)
{
    size_t kept = 0;
    for (size_t i = 0; i < done_count; i++) {
        bool present = false;
        for (size_t j = 0; j < count; j++)
            present |= list[j].plug == done[i];
        if (present)
            done[kept++] = done[i];
    }
    done_count = kept;
    if (done_count < DONE_MAX)
        done[done_count++] = plug;
}

static void log_problem(void *context, const char *message)
{
    (void)context;
    printf("rules: %s\n", message);
}

static char *read_defaults(size_t *size)
{
    *size = 0;
    int h = file_open(DEFAULTS_PATH, FILE_READ);
    if (h < 0)
        return NULL;
    char *text = malloc(DISK_SVC_RULES_MAX);
    long n = text != NULL ? file_read(h, text, DISK_SVC_RULES_MAX) : -1;
    handle_close(h);
    if (n < 0) {
        free(text);
        return NULL;
    }
    *size = (size_t)n;
    return text;
}

/* The rules as they are now: read again for every volume that appears,
 * so root's change counts from the next stick. */
static void load_rules(struct diskk_rules *rules)
{
    size_t defaults_size;
    char *defaults = read_defaults(&defaults_size);
    char *own = malloc(DISK_SVC_RULES_MAX);
    long own_size = own != NULL ? disk_service_rules(own, DISK_SVC_RULES_MAX) : -ENOMEM;
    if (own_size < 0 && own_size != -ENOENT)
        printf("rules: root's disks.conf can't be read (%s): only the defaults count\n",
               error_name((int)-own_size));
    diskk_rules_read(rules, defaults, defaults_size, own_size >= 0 ? own : NULL,
                     own_size >= 0 ? (size_t)own_size : 0, log_problem, NULL);
    free(defaults);
    free(own);
}

static void describe(const struct volume_device *v, const struct diskk_rule *rule, char *out,
                     size_t size)
{
    char serial[10];
    diskk_serial_format(v->serial, serial);
    if (rule != NULL && rule->name[0] != '\0')
        snprintf(out, size, "%s (%s, %s \"%s\")", v->name, v->kind, serial, rule->name);
    else if (v->serial != 0)
        snprintf(out, size, "%s (%s, %s)", v->name, v->kind, serial);
    else
        snprintf(out, size, "%s (%s)", v->name, v->kind);
}

static void mount_one(const struct volume_device *v, const struct diskk_decision *d)
{
    char who[120];
    describe(v, d->rule, who, sizeof who);
    struct disk_svc_mount in = { .plug = v->plug };
    strlcpy(in.device, v->name, sizeof in.device);
    strlcpy(in.place, d->place, sizeof in.place);
    in.flags = d->read_only ? DISK_SVC_READ_ONLY : 0;
    char path[FILE_PATH_MAX];
    int err = disk_service_mount(&in, path);
    if (err < 0 && d->place[0] != '\0' && (err == -EEXIST || err == -EINVAL)) {
        printf("%s: its rule's folder %s %s; mounted at the next /diskN instead\n", who,
               d->place, err == -EEXIST ? "already exists" : "was refused");
        in.place[0] = '\0';
        err = disk_service_mount(&in, path);
    }
    if (err == 0)
        printf("%s: mounted at %s%s%s\n", who, path, d->read_only ? ", read-only" : "",
               d->rule != NULL ? " (its rule)" : "");
    else if (err != -ESTALE)                /* pulled out meanwhile: nothing to say */
        printf("%s: not mounted (%s)\n", who, error_name(-err));
}

static void look(void)
{
    static struct volume_device list[LIST_MAX];
    long total = volume_list(list, LIST_MAX);
    if (total < 0) {
        printf("can't list the volumes (%s)\n", error_name((int)-total));
        return;
    }
    size_t count = (size_t)total < LIST_MAX ? (size_t)total : LIST_MAX;
    bool loaded = false;
    static struct diskk_rules rules;
    for (size_t i = 0; i < count; i++) {
        const struct volume_device *v = &list[i];
        if (is_done(v->plug))
            continue;
        mark_done(v->plug, list, count);
        if (!loaded) {
            load_rules(&rules);
            loaded = true;
        }
        struct diskk_decision d;
        diskk_decide(&rules, v, &d);
        if (d.action == DISKK_MOUNT) {
            mount_one(v, &d);
        } else if (d.action == DISKK_SKIP_RULE) {
            char who[120];
            describe(v, d.rule, who, sizeof who);
            printf("%s: left unmounted (%s says never; `mount` mounts it by hand)\n", who,
                   d.rule != NULL ? "its rule" : "[all]");
        }
    }
}

static int serve(void)
{
    int err = disk_service_attach();
    if (err == -EPERM) {
        printf("diskk: only the disk service may run this (initk starts it from "
               "/res/services/diskk.conf)\n");
        return 2;
    }
    if (err < 0) {
        printf("could not attach as the disk service (%s)\n", error_name(-err));
        return 3;
    }
    printf("attached: which volumes are mounted, and where, is decided here\n");
    for (;;) {
        int r = disk_service_wait(UINT64_MAX);
        if (r == 1) {
            look();
        } else if (r == -EPERM) {
            printf("no longer the disk service: stopping\n");
            return 3;
        } else if (r < 0 && r != -EINTR) {
            printf("waiting for the kernel failed (%s)\n", error_name(-r));
            sleep_ms(100);
        }
    }
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return diskk_selftest();
    if (argc != 1) {
        printf("usage: diskk            the disk service (initk starts it)\n"
               "       diskk --selftest the rules and the decisions\n");
        return 2;
    }
    return serve();
}

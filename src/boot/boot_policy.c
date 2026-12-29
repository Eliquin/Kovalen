/*
 * boot_policy.c - see boot_policy.h.
 *
 * Runs once per boot, before the boot loader's memory is given back and
 * before the kernel heap exists: nothing here allocates. The list is
 * indexed in place (an entry per line, into a table the caller gives),
 * sorted by path with heapsort - O(n log n) whatever its order, no
 * recursion - and looked up by binary search. Hashing the files is the
 * real cost (BLAKE2B, a few hundred MB/s): each file is hashed once.
 */
#include "boot/boot_policy.h"
#include "boot/boot_info.h"
#include "lib/string.h"
#include "lib/kprintf.h"

/* ------------------------------------------------------- the policy -- */

/* A built policy that is neither of the two (a damaged value, a bug):
 * judged as release, the stricter one - it fails CLOSED (G3c; before,
 * it was taken as development). Every function here that takes a policy
 * goes through this first, so they agree. */
static enum boot_policy known(enum boot_policy built)
{
    return built == BOOT_POLICY_DEVELOPMENT ? BOOT_POLICY_DEVELOPMENT : BOOT_POLICY_RELEASE;
}

const char *boot_policy_name(enum boot_policy policy)
{
    return known(policy) == BOOT_POLICY_RELEASE ? "release" : "development";
}

enum boot_policy boot_policy_choose(enum boot_policy built, const char *cmdline, bool *ignored)
{
    *ignored = false;
    built = known(built);
    if (cmdline == NULL)
        return built;
    if (built == BOOT_POLICY_RELEASE) {
        *ignored = boot_cmdline_contains(cmdline, "bootpolicy=development");
        return BOOT_POLICY_RELEASE;
    }
    return boot_cmdline_contains(cmdline, "bootpolicy=release") ? BOOT_POLICY_RELEASE
                                                                : BOOT_POLICY_DEVELOPMENT;
}

/* ----------------------------------------- the options that weaken -- */

const char *const boot_policy_weakening[] = {
    "iommu=off",                    /* no DMA isolation                       */
    "iommu=lax",                    /* devices without a driver reach all RAM */
    "intremap=off",                 /* no interrupt remapping                 */
    "securityk=off",                /* the security service off ...           */
    "securityd=off",                /* ... by its old name                    */
    "service.securityk=off",        /* ... and by initk's name                */
    "execpolicy=off",               /* no execution control                   */
    "reset-root-password",          /* root's password reset at the keyboard  */
    "test-keep-default-password",   /* the default password kept              */
    NULL,
};

static bool is_weakening(const char *word, size_t length)
{
    /* Any service turned off by initk's boot option (service.NAME=off),
     * not only securityk: the accounts, sessions or disks service off is
     * no less a protection gone, and initk takes the option before it
     * looks at which services are required (the outside audit of
     * src/boot). A development kernel still takes it: the boot policy
     * test turns sessionk off on purpose. */
    static const char prefix[] = "service.", suffix[] = "=off";
    size_t p = sizeof prefix - 1, s = sizeof suffix - 1;
    if (length > p + s && strncmp(word, prefix, p) == 0 &&
        strncmp(word + length - s, suffix, s) == 0)
        return true;
    for (size_t i = 0; boot_policy_weakening[i] != NULL; i++)
        if (strlen(boot_policy_weakening[i]) == length &&
            strncmp(boot_policy_weakening[i], word, length) == 0)
            return true;
    return false;
}

bool boot_policy_takes_weakening(enum boot_policy built, const char *cmdline, const char *word,
                                 bool *ignored)
{
    *ignored = false;
    if (cmdline == NULL || !boot_cmdline_contains(cmdline, word))
        return false;
    if (known(built) == BOOT_POLICY_RELEASE) {
        *ignored = true;
        return false;
    }
    return true;
}

size_t boot_policy_options_in_effect(enum boot_policy built, const char *cmdline, char *out,
                                     size_t size)
{
    if (size == 0)
        return 0;
    built = known(built);
    size_t used = 0;
    const char *p = cmdline != NULL ? cmdline : "";
    while (*p) {
        while (*p == ' ')
            p++;
        const char *start = p;
        while (*p && *p != ' ')
            p++;
        size_t length = (size_t)(p - start);
        if (length == 0 || (built == BOOT_POLICY_RELEASE && is_weakening(start, length)))
            continue;
        size_t need = length + (used > 0 ? 1 : 0);
        if (used + need + 1 > size)
            continue;                           /* never half a word */
        if (used > 0)
            out[used++] = ' ';
        memcpy(out + used, start, length);
        used += length;
    }
    out[used] = '\0';
    return used;
}

/* --------------------------------------------------------- the files -- */

/* tools/secureboot/check_required.sh reads this list (one quoted path per
 * line, up to the NULL) when a stick is made, and refuses an image that
 * lacks one of them: keep that form. */
const char *const boot_policy_required[] = {
    "/boot/kernel.elf",
    "/boot/bin/initk",          /* process 1: starts and keeps the services */
    "/boot/bin/securityk",      /* the only writer of the security store    */
    "/boot/bin/accountk",       /* the password checks (says who logs in)   */
    "/boot/bin/sessionk",       /* the session manager                      */
    "/boot/bin/login",          /* where passwords are typed                */
    "/boot/bin/desktop",        /* the person's session; the lock screen    */
    /* Their service files too: without them initk never starts them, and
     * a release built from a tree that lost one would otherwise not notice
     * (the list is made from the files that are there). */
    "/boot/res/services/accountk.conf",
    "/boot/res/services/securityk.conf",    /* initk starts securityk from it */
    "/boot/res/services/sessionk.conf",
    NULL,
};

#define SERVICES_FOLDER "/boot/res/services/"

enum boot_file_class boot_policy_class(const char *path)
{
    for (size_t i = 0; boot_policy_required[i] != NULL; i++)
        if (strcmp(path, boot_policy_required[i]) == 0)
            return BOOT_FILE_CRITICAL;
    /* A program loaded from /boot/<name> or /boot/boot/<name> is found as
     * /bin/<name> too (src/proc/programs.c): class it as that program. */
    static const char *const aliases[] = { "/boot/boot/", "/boot/" };
    for (size_t a = 0; a < 2; a++) {
        size_t n = strlen(aliases[a]);
        if (strncmp(path, aliases[a], n) != 0 || strchr(path + n, '/') != NULL)
            continue;
        for (size_t i = 0; boot_policy_required[i] != NULL; i++)
            if (strncmp(boot_policy_required[i], "/boot/bin/", 10) == 0 &&
                strcmp(path + n, boot_policy_required[i] + 10) == 0)
                return BOOT_FILE_CRITICAL;
        break;
    }
    size_t n = sizeof SERVICES_FOLDER - 1;
    if (strncmp(path, SERVICES_FOLDER, n) == 0 && path[n] != '\0')
        return BOOT_FILE_CRITICAL;
    return BOOT_FILE_OPTIONAL;
}

/* ---------------------------------------------------- reading the list -- */

#define HASH_HEX  (2 * BLAKE2B_SIZE)
#define PATH_AT   (HASH_HEX + 2)        /* the path's offset in its line */

static bool lower_hex(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

static uint8_t hex_value(char c)
{
    return (uint8_t)(c <= '9' ? c - '0' : c - 'a' + 10);
}

/* A character a boot file's path may have. Deliberately narrow: what the
 * build writes, and nothing a reader could take two ways (no spaces, no
 * backslash - b2sum's escape - no control characters). */
static bool path_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '/' || c == '.' || c == '_' || c == '-' || c == '+';
}

/* NULL if `path` (n bytes) is a path the list may hold, else why not. */
static const char *path_problem(const char *path, size_t n)
{
    if (n > BOOT_PATH_MAX)
        return "a path is too long";
    if (n < 7 || memcmp(path, "/boot/", 6) != 0)
        return "a path is not under /boot/";
    for (size_t i = 0; i < n; i++)
        if (!path_char(path[i]))
            return "a path has a character it may not have";
    if (path[n - 1] == '/')
        return "a path names a folder";
    /* Every part between slashes: not empty, not "." or "..". */
    size_t start = 1;
    for (size_t i = 1; i <= n; i++) {
        if (i < n && path[i] != '/')
            continue;
        size_t part = i - start;
        if (part == 0 || (part == 1 && path[start] == '.') ||
            (part == 2 && path[start] == '.' && path[start + 1] == '.'))
            return "a path has an empty, \".\" or \"..\" part";
        start = i + 1;
    }
    return NULL;
}

static const char *entry_path(const struct boot_list *list, const struct boot_list_entry *e)
{
    return list->text + e->line + PATH_AT;
}

/* Paths in byte order, a shorter one first when it is the other's start. */
static int path_order(const char *a, size_t an, const char *b, size_t bn)
{
    int c = memcmp(a, b, an < bn ? an : bn);
    if (c != 0)
        return c;
    return an < bn ? -1 : an > bn ? 1 : 0;
}

static int entry_order(const struct boot_list *list, const struct boot_list_entry *a,
                       const struct boot_list_entry *b)
{
    return path_order(entry_path(list, a), a->path_length, entry_path(list, b), b->path_length);
}

static void sift_down(struct boot_list *list, size_t root, size_t count)
{
    struct boot_list_entry *e = list->entries;
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= count)
            return;
        if (child + 1 < count && entry_order(list, &e[child], &e[child + 1]) < 0)
            child++;
        if (entry_order(list, &e[root], &e[child]) >= 0)
            return;
        struct boot_list_entry t = e[root];
        e[root] = e[child];
        e[child] = t;
        root = child;
    }
}

static void sort_entries(struct boot_list *list)
{
    size_t n = list->count;
    struct boot_list_entry *e = list->entries;
    for (size_t i = n / 2; i-- > 0;)
        sift_down(list, i, n);
    for (size_t end = n; end-- > 1;) {
        struct boot_list_entry t = e[0];
        e[0] = e[end];
        e[end] = t;
        sift_down(list, 0, end);
    }
}

static void damaged(struct boot_list *list, uint32_t line, const char *why)
{
    list->state = BOOT_LIST_DAMAGED;
    list->bad_line = line;
    strlcpy(list->problem, why, sizeof list->problem);
    list->count = 0;                    /* a damaged list lists nothing */
}

void boot_list_read(struct boot_list *list, const char *text, size_t size,
                    struct boot_list_entry *entries, size_t capacity)
{
    memset(list, 0, sizeof *list);
    list->text = text;
    list->size = size;
    list->entries = entries;
    list->capacity = capacity;
    if (text == NULL) {
        list->state = BOOT_LIST_ABSENT;
        return;
    }
    if (size == 0) {
        list->state = BOOT_LIST_EMPTY;
        return;
    }
    if (size > BOOT_LIST_MAX_BYTES) {
        damaged(list, 0, "the list is too big");
        return;
    }
    if (text[size - 1] != '\n') {
        damaged(list, 0, "the last line is cut off (no newline)");
        return;
    }

    uint32_t line_number = 0;
    size_t i = 0;
    while (i < size) {
        line_number++;
        size_t start = i;
        while (text[i] != '\n')         /* stops: the last byte is '\n' */
            i++;
        size_t length = i - start;
        i++;
        const char *line = text + start;
        if (length < BOOT_LIST_LINE_MIN) {
            damaged(list, line_number, length == 0 ? "an empty line" : "a line is too short");
            return;
        }
        for (size_t k = 0; k < HASH_HEX; k++)
            if (!lower_hex(line[k])) {
                damaged(list, line_number, "a hash is not 128 lowercase hex digits");
                return;
            }
        if (line[HASH_HEX] != ' ' || (line[HASH_HEX + 1] != ' ' && line[HASH_HEX + 1] != '*')) {
            damaged(list, line_number, "no two spaces between the hash and the path");
            return;
        }
        const char *why = path_problem(line + PATH_AT, length - PATH_AT);
        if (why != NULL) {
            damaged(list, line_number, why);
            return;
        }
        if (list->count == capacity) {
            damaged(list, line_number, "too many lines");
            return;
        }
        struct boot_list_entry *e = &entries[list->count++];
        e->line = (uint32_t)start;
        e->path_length = (uint16_t)(length - PATH_AT);
        e->seen = 0;
        e->reserved = 0;
    }

    sort_entries(list);
    for (size_t k = 1; k < list->count; k++)
        if (entry_order(list, &entries[k - 1], &entries[k]) == 0) {
            /* Which line came second, for the message. */
            uint32_t later = entries[k - 1].line > entries[k].line ? entries[k - 1].line
                                                                   : entries[k].line;
            uint32_t n = 1;
            for (uint32_t c = 0; c < later; c++)
                n += text[c] == '\n';
            damaged(list, n, "a path is listed twice");
            return;
        }
    list->state = BOOT_LIST_VALID;
}

static struct boot_list_entry *find(struct boot_list *list, const char *path, size_t n)
{
    size_t low = 0, high = list->count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        struct boot_list_entry *e = &list->entries[mid];
        int c = path_order(entry_path(list, e), e->path_length, path, n);
        if (c == 0)
            return e;
        if (c < 0)
            low = mid + 1;
        else
            high = mid;
    }
    return NULL;
}

void boot_list_bind(struct boot_list *list, const char *expected_hex)
{
    if (list->state != BOOT_LIST_VALID || expected_hex == NULL)
        return;
    /* The list without its kernel line, which is all the build knew when
     * it linked the kernel: the bytes before that line, then after it. */
    static const char kernel_path[] = "/boot/kernel.elf";
    const struct boot_list_entry *k = find(list, kernel_path, sizeof kernel_path - 1);
    size_t cut = list->size, resume = list->size;
    if (k != NULL) {
        cut = k->line;
        resume = k->line + PATH_AT + k->path_length + 1;    /* past its '\n' */
    }
    struct blake2b state;
    uint8_t hash[BLAKE2B_SIZE];
    blake2b_init(&state);
    blake2b_update(&state, list->text, cut);
    blake2b_update(&state, list->text + resume, list->size - resume);
    blake2b_final(&state, hash);
    uint8_t difference = 0;
    for (size_t b = 0; b < BLAKE2B_SIZE; b++) {
        char hi = expected_hex[2 * b], lo = expected_hex[2 * b + 1];
        difference |= (uint8_t)(!lower_hex(hi) | !lower_hex(lo));
        difference |= (uint8_t)((hex_value(hi) << 4 | hex_value(lo)) ^ hash[b]);
    }
    if (difference != 0) {
        list->state = BOOT_LIST_FOREIGN;
        list->count = 0;                /* it lists nothing */
        strlcpy(list->problem, "not the list this kernel was built with",
                sizeof list->problem);
    }
}

enum boot_list_answer boot_list_check(struct boot_list *list, const char *path,
                                      size_t path_length, const uint8_t hash[BLAKE2B_SIZE])
{
    if (list->state != BOOT_LIST_VALID)
        return BOOT_LIST_UNLISTED;
    struct boot_list_entry *e = find(list, path, path_length);
    if (e == NULL)
        return BOOT_LIST_UNLISTED;
    e->seen = 1;
    const char *hex = list->text + e->line;
    /* Every byte compared, whatever the first difference: no early exit
     * that would tell how much of a hash was right. */
    uint8_t difference = 0;
    for (size_t b = 0; b < BLAKE2B_SIZE; b++)
        difference |= (uint8_t)((hex_value(hex[2 * b]) << 4 | hex_value(hex[2 * b + 1])) ^ hash[b]);
    return difference == 0 ? BOOT_LIST_MATCH : BOOT_LIST_MISMATCH;
}

/* ------------------------------------------------------ the verdict -- */

static void fail_closed(struct boot_policy_result *out, const char *format, const char *what)
{
    out->critical_problems++;
    if (!out->fails_closed) {
        out->fails_closed = true;
        ksnprintf(out->reason, sizeof out->reason, format, what);
    }
}

static void note_left_out(struct boot_policy_result *out, const char *path)
{
    out->left_out++;
    if (out->first_problem[0] == '\0')
        strlcpy(out->first_problem, path, sizeof out->first_problem);
}

/* A list a release boot can't go on without: its reason. */
static void list_unusable(struct boot_policy_result *out, const struct boot_list *list)
{
    out->fails_closed = true;
    switch (list->state) {
    case BOOT_LIST_ABSENT:
        strlcpy(out->reason, "there is no list of hashes on the boot stick, so no boot file "
                "can be checked", sizeof out->reason);
        break;
    case BOOT_LIST_EMPTY:
        strlcpy(out->reason, "the list of hashes on the boot stick is empty, so no boot file "
                "can be checked", sizeof out->reason);
        break;
    case BOOT_LIST_FOREIGN:
        strlcpy(out->reason, "the list of hashes on the boot stick is not the one this kernel "
                "was built with, so no boot file can be trusted", sizeof out->reason);
        break;
    default:
        if (list->bad_line > 0)
            ksnprintf(out->reason, sizeof out->reason,
                      "the list of hashes is damaged (line %u: %s), so no boot file can be "
                      "checked", list->bad_line, list->problem);
        else
            ksnprintf(out->reason, sizeof out->reason,
                      "the list of hashes is damaged (%s), so no boot file can be checked",
                      list->problem);
        break;
    }
}

void boot_policy_judge(enum boot_policy policy, struct boot_list *list,
                       struct boot_file *files, size_t count, struct boot_policy_result *out)
{
    memset(out, 0, sizeof *out);
    out->policy = known(policy);
    out->list = list->state;
    out->list_entries = list->state == BOOT_LIST_VALID ? (uint32_t)list->count : 0;

    for (size_t i = 0; i < count; i++)
        files[i].critical = boot_policy_class(files[i].path) == BOOT_FILE_CRITICAL;

    if (list->state != BOOT_LIST_VALID) {
        /* Nothing can be checked. Development: every file is used, as
         * before there were lists. Release: the rescue console. */
        for (size_t i = 0; i < count; i++)
            files[i].outcome = BOOT_FILE_UNCHECKED;
        list_unusable(out, list);
        /* Release: an unchecked file is never used - the caller leaves
         * every one out (the kernel's own file aside: it is running). */
        if (out->policy == BOOT_POLICY_RELEASE)
            for (size_t i = 0; i < count; i++)
                if (files[i].data != NULL && strcmp(files[i].path, "/boot/kernel.elf") != 0)
                    out->left_out++;
        out->verdict = out->policy == BOOT_POLICY_RELEASE ? BOOT_VERDICT_RESCUE
                                                          : BOOT_VERDICT_UNCHECKED;
        return;
    }

    for (size_t i = 0; i < count; i++) {
        struct boot_file *f = &files[i];
        size_t n = strlen(f->path);
        bool kernel = strcmp(f->path, "/boot/kernel.elf") == 0;
        if (f->data == NULL) {
            /* Not given at all (only the kernel's own file can be so):
             * nothing to hash. As missing, if listed; as unlisted if not. */
            f->outcome = BOOT_FILE_UNLISTED;
            continue;
        }
        uint8_t hash[BLAKE2B_SIZE];
        blake2b(f->data, f->size, hash);
        switch (boot_list_check(list, f->path, n, hash)) {
        case BOOT_LIST_MATCH:
            f->outcome = BOOT_FILE_MATCHED;
            out->checked++;
            out->kernel_checked = out->kernel_checked || kernel;
            break;
        case BOOT_LIST_MISMATCH:
            f->outcome = BOOT_FILE_CHANGED;
            out->checked++;
            out->changed++;
            out->kernel_checked = out->kernel_checked || kernel;
            note_left_out(out, f->path);
            if (f->critical)
                fail_closed(out, kernel ? "the kernel (%s) does not match its hash"
                                        : "the critical file %s does not match its hash",
                            f->path);
            break;
        case BOOT_LIST_UNLISTED:
            f->outcome = BOOT_FILE_UNLISTED;
            out->unlisted++;
            note_left_out(out, f->path);
            if (f->critical)
                fail_closed(out, "the critical file %s is not in the list of hashes", f->path);
            break;
        }
    }

    /* The required files: each must be in the list... */
    for (size_t r = 0; boot_policy_required[r] != NULL; r++) {
        const char *path = boot_policy_required[r];
        if (find(list, path, strlen(path)) != NULL)
            continue;
        bool loaded = false;            /* then it was counted above */
        for (size_t i = 0; i < count && !loaded; i++)
            loaded = files[i].data != NULL && strcmp(files[i].path, path) == 0;
        if (!loaded)
            fail_closed(out, "the critical file %s is not in the list of hashes", path);
    }
    /* ...and every critical file the list names must have been loaded. */
    for (size_t k = 0; k < list->count; k++) {
        struct boot_list_entry *e = &list->entries[k];
        if (e->seen)
            continue;
        char path[BOOT_PATH_MAX + 1];
        memcpy(path, entry_path(list, e), e->path_length);
        path[e->path_length] = '\0';
        if (boot_policy_class(path) != BOOT_FILE_CRITICAL)
            continue;               /* an optional file not on this stick: fine */
        out->missing++;
        fail_closed(out, strcmp(path, "/boot/kernel.elf") == 0
                             ? "the kernel's own file (%s) was not given by the boot "
                               "loader, so it can't be checked"
                             : "the critical file %s is missing (listed, but not loaded)",
                    path);
    }

    if (out->fails_closed && out->policy == BOOT_POLICY_RELEASE)
        out->verdict = BOOT_VERDICT_RESCUE;
    else if (out->left_out > 0 || out->fails_closed)
        out->verdict = BOOT_VERDICT_DEGRADED;
    else
        out->verdict = BOOT_VERDICT_MET;
}

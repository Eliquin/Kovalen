/*
 * kondensar - zip, tar, tar.gz and gzip archives from the console:
 *
 *   kondensar list    ARCHIVE                 what is inside
 *   kondensar test    ARCHIVE [ENTRY...]      read everything, check CRCs
 *   kondensar extract ARCHIVE [ENTRY...] [-C FOLDER]
 *   kondensar create  ARCHIVE FILE-OR-FOLDER...
 *   kondensar add     ARCHIVE FILE-OR-FOLDER...
 *   kondensar help [COMMAND]
 *   kondensar install|uninstall|apps|pack ...   installed apps (install.c)
 *
 * Everything is done by the Kondensar library (user/include/kondensar.h);
 * this file reads the command line, prints progress lines ("extract  42%
 * photos/a.jpg") and the library's warnings, asks about existing files,
 * and cancels when Esc or Ctrl+C is pressed (the library then deletes the
 * file it was writing). The exit code is the library's status: 0 done,
 * 1 done with entries skipped, 2 a wrong command line, else a KZ_ERR_*
 * number (kondensar.h).
 *
 * From the kernel shell: `run kondensar list /disk/photos.zip`.
 */
#include "kovalen.h"
#include "kondensar.h"
#include "lib/time.h"
#include "kapp.h"
#include "lib/safe_name.h"

#define EXIT_USAGE 2

/*
 * Every line that holds something from an archive or a command line - an
 * entry's name, a link's target, the library's messages (which quote
 * names), a path - is printed through say(): safe_vformat writes each %s
 * argument with every control byte escaped (\x1b, \u009b, and \n too), so
 * a name can't move the cursor, erase lines, forge a "fine" line or make
 * the overwrite question show another file (audit 18 M5, K1874; the same
 * rule as the other commands, lib/safe_name.h).
 */
static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...)
{
    va_list args, copy;
    va_start(args, format);
    va_copy(copy, args);
    int raw = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    /* Made safe, a byte grows to at most 6 ("\u009b" for a C1 pair). */
    size_t size = raw > 0 ? (size_t)raw * 6 + 1 : 1;
    static char fallback[1024];
    char *out = malloc(size);
    if (out == NULL) {
        out = fallback;                     /* cut short, still safe */
        size = sizeof fallback;
    }
    safe_vformat(out, size, format, args);
    va_end(args);
    printf("%s", out);
    if (out != fallback)
        free(out);
}

/* ------------------------------------------------------------ the help -- */

static const char *const help_general =
    "kondensar - zip, tar, tar.gz and gzip archives\n"
    "\n"
    "  kondensar list ARCHIVE              what is inside\n"
    "  kondensar test ARCHIVE [ENTRY...]   read it all and check every checksum\n"
    "  kondensar extract ARCHIVE [ENTRY...] [-C FOLDER]\n"
    "  kondensar create ARCHIVE FILE-OR-FOLDER...\n"
    "  kondensar add ARCHIVE FILE-OR-FOLDER...   (zip, tar, tar.gz)\n"
    "  kondensar help COMMAND              that command's options\n"
    "\n"
    "Apps (one file each, NAME.kapp - a zip of the app's folder):\n"
    "  kondensar install FILE.kapp [--yes]  root: install or update it ('install')\n"
    "  kondensar uninstall NAME [--delete-data] [--yes]   root ('uninstall')\n"
    "  kondensar apps                       the installed apps ('apps')\n"
    "  kondensar apps check NAME            every file of it that changed ('apps check')\n"
    "  kondensar pack FOLDER [FILE.kapp]    an app's folder into one file\n"
    "\n"
    "The format is told by the archive's content (by its name when creating:\n"
    ".zip, .tar, .tar.gz or .tgz, .gz). Esc or Ctrl+C cancels; nothing half\n"
    "written is left behind. Extraction refuses names that would land outside\n"
    "the folder, never makes links, checks the free space and FAT32's 4 GiB\n"
    "limit first, and stops at zip bombs (see `kondensar help extract`).\n"
    "Exit code: 0 done, 1 done with entries skipped, 2 wrong command line,\n"
    "else the error's number.\n";

static const char *const help_list =
    "kondensar list ARCHIVE [-q]\n"
    "  Each entry: its size, its date, its name (folders end in /). Marks:\n"
    "  [link] [encrypted] [unsupported] [unsafe name] - those are never\n"
    "  extracted. -q: names only.\n";

static const char *const help_test =
    "kondensar test ARCHIVE [ENTRY...] [-q] [limits]\n"
    "  Reads every entry (or those named; a folder means all inside it) and\n"
    "  checks its size and CRC-32, writing nothing. The limits are as for\n"
    "  extract. -q: no progress lines.\n";

static const char *const help_extract =
    "kondensar extract ARCHIVE [ENTRY...] [options]\n"
    "  -C FOLDER, --to FOLDER  extract into FOLDER (made if missing; default .)\n"
    "  Files that exist:  --ask (the default) --skip --overwrite --rename\n"
    "                     (--rename keeps both: \"name (2).txt\")\n"
    "  --strict-names   refuse names the disk can't hold (default: rename them,\n"
    "                   e.g. a:b -> a_b on FAT, with a note)\n"
    "  --skip-bad       skip refused entries and extract the rest (default:\n"
    "                   one refused entry and nothing is extracted)\n"
    "  --flat           every file straight into FOLDER, no subfolders\n"
    "  --dry-run        check everything (names, limits, space), write nothing\n"
    "  -q               no progress lines\n"
    "  Limits (against zip bombs):\n"
    "  --max-size SIZE      all data together (default 16G)\n"
    "  --max-entries N      (default 100000)\n"
    "  --max-ratio N        uncompressed:compressed per entry (default 1000;\n"
    "                       0 = no ratio limit)\n"
    "  --no-limits          none of the three\n"
    "  SIZE takes K, M, G or T (1024s).\n"
    "  Always refused: absolute names, \"..\", drive letters, links (never\n"
    "  made or followed), encrypted entries, files of 4 GiB or more on FAT32,\n"
    "  more data than the free space. Files get mode 0644, folders 0755.\n";

static const char *const help_create =
    "kondensar create ARCHIVE FILE-OR-FOLDER... [options]\n"
    "kondensar add ARCHIVE FILE-OR-FOLDER... [options]\n"
    "  Names inside are relative: a folder goes in under its own name; FOLDER/.\n"
    "  puts what is in it. Links and devices are skipped with a warning.\n"
    "  --format zip|tar|tar.gz|gz   (default: from ARCHIVE's name)\n"
    "  -0 ... -9, --level N   compression: 0 stores, 9 is smallest (default 6)\n"
    "  --replace      create over an existing archive (default: refused)\n"
    "  --no-verify    don't test the new archive before putting it in place\n"
    "  -q             no progress lines\n"
    "  The archive is written under a temporary name and renamed into place\n"
    "  once whole, tested and on the disk. add: entries of the same name are\n"
    "  replaced.\n";

static int help(const char *topic)
{
    if (topic == NULL)
        printf("%s", help_general);
    else if (strcmp(topic, "list") == 0)
        printf("%s", help_list);
    else if (strcmp(topic, "test") == 0)
        printf("%s", help_test);
    else if (strcmp(topic, "extract") == 0 || strcmp(topic, "x") == 0)
        printf("%s", help_extract);
    else if (strcmp(topic, "create") == 0 || strcmp(topic, "add") == 0)
        printf("%s", help_create);
    else {
        say("kondensar: no help on \"%s\"\n\n", topic);
        printf("%s", help_general);
        return EXIT_USAGE;
    }
    return 0;
}

static int usage(const char *what, const char *command)
{
    say("kondensar: %s (see `kondensar help%s%s`)\n", what, command ? " " : "",
           command ? command : "");
    return EXIT_USAGE;
}

/* --------------------------------------------------------- small helps -- */

static void format_size(uint64_t bytes, char *out, size_t size)
{
    static const char units[] = "KMGT";
    if (bytes < 1024) {
        snprintf(out, size, "%lu B", (unsigned long)bytes);
        return;
    }
    uint64_t scaled = bytes * 10 / 1024;
    int unit = 0;
    while (scaled >= 10240 && unit < 3) {
        scaled /= 1024;
        unit++;
    }
    snprintf(out, size, "%lu.%lu %ciB", (unsigned long)(scaled / 10),
             (unsigned long)(scaled % 10), units[unit]);
}

/* "16G" -> 16 GiB; false if it isn't a size. */
static bool parse_size(const char *text, uint64_t *out)
{
    uint64_t v = 0;
    const char *p = text;
    if (*p < '0' || *p > '9')
        return false;
    while (*p >= '0' && *p <= '9') {
        if (v > (UINT64_MAX - 9) / 10)
            return false;
        v = v * 10 + (uint64_t)(*p++ - '0');
    }
    int shift = 0;
    switch (*p) {
    case '\0': break;
    case 'k': case 'K': shift = 10; break;
    case 'm': case 'M': shift = 20; break;
    case 'g': case 'G': shift = 30; break;
    case 't': case 'T': shift = 40; break;
    default: return false;
    }
    if (*p != '\0' && p[1] != '\0' && !(p[1] == 'B' && p[2] == '\0') &&
        !(p[1] == 'i' && p[2] == 'B' && p[3] == '\0'))
        return false;
    if (shift && v > (UINT64_MAX >> shift))
        return false;
    *out = v << shift;
    return true;
}

static void append(char *out, size_t size, const char *text)
{
    size_t n = strlen(out);
    if (n < size)
        strlcpy(out + n, text, size - n);
}

/* ------------------------------------------------------ cancel, progress -- */

static volatile int interrupted;        /* set by the SIGINT handler */

static void on_interrupt(int signal, struct signal_info *info, struct signal_context *context)
{
    (void)signal; (void)info; (void)context;
    interrupted = 1;
}

struct ui {
    bool quiet;
    bool cancelled;                     /* Esc or Ctrl+C seen               */
    uint64_t cancel_after;              /* tests: cancel past this many bytes */
    int last_phase;
    int last_percent;
    uint64_t last_mib;
    bool asked_once;
};

/* Esc (alone, not the start of an arrow key's sequence) or Ctrl+C typed? */
static bool cancel_key_typed(void)
{
    char keys[32];
    long n = console_read_timeout(keys, sizeof keys, 0);
    for (long i = 0; i < n; i++) {
        if (keys[i] == 0x03)
            return true;
        if (keys[i] == 0x1b && (i + 1 == n || (keys[i + 1] != '[' && keys[i + 1] != 'O')))
            return true;
    }
    return false;
}

static const char *phase_word(enum kz_phase phase)
{
    switch (phase) {
    case KZ_PHASE_OPEN:    return "reading";
    case KZ_PHASE_CHECK:   return "checking";
    case KZ_PHASE_EXTRACT: return "extract";
    case KZ_PHASE_TEST:    return "test";
    case KZ_PHASE_CREATE:  return "create";
    case KZ_PHASE_VERIFY:  return "verify";
    }
    return "working";
}

static bool on_progress(const struct kz_progress *p, void *user)
{
    struct ui *ui = user;
    if (interrupted || cancel_key_typed())
        ui->cancelled = true;
    if (ui->cancel_after != 0 && p->done_bytes >= ui->cancel_after)
        ui->cancelled = true;
    if (ui->cancelled)
        return false;
    if (ui->quiet)
        return true;
    if ((int)p->phase != ui->last_phase) {
        ui->last_phase = (int)p->phase;
        ui->last_percent = -1;
        ui->last_mib = 0;
    }
    int percent = -1;
    if (p->total_bytes > 0)
        percent = (int)(p->done_bytes * 100 / p->total_bytes);
    else if (p->total_entries > 0)
        percent = (int)(p->done_entries * 100 / p->total_entries);
    if (percent > 100)
        percent = 100;
    const char *name = p->current ? p->current : "";
    if (percent >= 0) {
        if (percent == ui->last_percent)
            return true;
        ui->last_percent = percent;
        say("%-8s %3d%%  %s\n", phase_word(p->phase), percent, name);
    } else {
        uint64_t mib = p->done_bytes >> 20;
        if (mib == ui->last_mib && p->done_bytes != 0)
            return true;
        ui->last_mib = mib;
        char size[24];
        format_size(p->done_bytes, size, sizeof size);
        say("%-8s %s  %s\n", phase_word(p->phase), size, name);
    }
    return true;
}

static void on_report(enum kz_severity severity, const char *name, int status,
                      const char *message, void *user)
{
    (void)user; (void)status;
    const char *word = severity == KZ_NOTE ? "note" : severity == KZ_WARNING ? "skipped" : "refused";
    if (name != NULL && name[0] != '\0' && strstr(message, name) == NULL)
        say("%s: %s: %s\n", word, name, message);
    else
        say("%s: %s\n", word, message);
}

static enum kz_answer on_existing(const char *path, const struct kz_entry *entry, void *user)
{
    (void)entry;
    struct ui *ui = user;
    for (;;) {
        say("%s exists. [s]kip, [o]verwrite, [r]ename (keep both); S, O, R: for all; "
               "[c]ancel? ", path);
        char line[16];
        long n = readline(line, sizeof line);
        if (n < 0 || interrupted) {
            say("\n");
            ui->cancelled = true;
            return KZ_ANSWER_CANCEL;
        }
        switch (line[0]) {
        case 's': return KZ_ANSWER_SKIP;
        case 'o': return KZ_ANSWER_OVERWRITE;
        case 'r': return KZ_ANSWER_RENAME;
        case 'S': return KZ_ANSWER_SKIP_ALL;
        case 'O': return KZ_ANSWER_OVERWRITE_ALL;
        case 'R': return KZ_ANSWER_RENAME_ALL;
        case 'c': case 'C': ui->cancelled = true; return KZ_ANSWER_CANCEL;
        default: break;
        }
    }
}

static struct ui the_ui = { .last_phase = -1, .last_percent = -1 };

static struct kz_callbacks callbacks(void)
{
    struct kz_callbacks c = {
        .progress = on_progress,
        .report = on_report,
        .ask_existing = on_existing,
        .user = &the_ui,
    };
    return c;
}

/* The end: the result's message, and the status as the exit code. */
static int finish(const char *verb, int status, const struct kz_result *r)
{
    char size[24];
    format_size(r->bytes, size, sizeof size);
    if (status == KZ_OK || status == KZ_SKIPPED) {
        say("%s: %lu files, %lu folders, %s", verb, (unsigned long)r->files,
               (unsigned long)r->folders, size);
        if (r->renamed)
            say(", %lu renamed", (unsigned long)r->renamed);
        if (r->skipped)
            say(", %lu skipped", (unsigned long)r->skipped);
        say("\n");
    } else if (status == KZ_ERR_CANCELLED) {
        say("cancelled: %s\n", r->message[0] ? r->message : "nothing half-written was left");
    } else {
        say("kondensar: %s\n", r->message[0] ? r->message : kz_status_name(status));
    }
    return status;
}

/* ------------------------------------------------------- the arguments -- */

struct args {
    const char *command;
    const char *archive;
    const char *items[256];
    size_t item_count;
    const char *target;
    enum kz_existing existing;
    bool strict_names, skip_bad, flat, dry_run;
    struct kz_limits limits;
    enum kz_format format;
    int level;
    bool replace, no_verify;
};

static int parse(int argc, char **argv, struct args *a)
{
    a->command = argv[1];
    a->existing = KZ_EXISTING_ASK;
    a->level = 6;
    kz_limits_default(&a->limits);
    for (int i = 2; i < argc; i++) {
        const char *s = argv[i];
        const char *value = i + 1 < argc ? argv[i + 1] : NULL;
#define NEEDS_VALUE() do { if (value == NULL) return usage("missing value after an option", a->command); i++; } while (0)
        if (s[0] != '-' || s[1] == '\0' || strcmp(s, "--") == 0) {
            if (strcmp(s, "--") == 0) {
                for (i++; i < argc; i++) {
                    if (a->archive == NULL)
                        a->archive = argv[i];
                    else if (a->item_count < 256)
                        a->items[a->item_count++] = argv[i];
                    else
                        return usage("too many names (256 at most)", a->command);
                }
                break;
            }
            if (a->archive == NULL)
                a->archive = s;
            else if (a->item_count < 256)
                a->items[a->item_count++] = s;
            else
                return usage("too many names (256 at most)", a->command);
        } else if (strcmp(s, "-q") == 0 || strcmp(s, "--quiet") == 0) {
            the_ui.quiet = true;
        } else if (strcmp(s, "-C") == 0 || strcmp(s, "--to") == 0) {
            NEEDS_VALUE();
            a->target = value;
        } else if (strcmp(s, "--ask") == 0) {
            a->existing = KZ_EXISTING_ASK;
        } else if (strcmp(s, "--skip") == 0) {
            a->existing = KZ_EXISTING_SKIP;
        } else if (strcmp(s, "--overwrite") == 0) {
            a->existing = KZ_EXISTING_OVERWRITE;
        } else if (strcmp(s, "--rename") == 0) {
            a->existing = KZ_EXISTING_RENAME;
        } else if (strcmp(s, "--strict-names") == 0) {
            a->strict_names = true;
        } else if (strcmp(s, "--skip-bad") == 0) {
            a->skip_bad = true;
        } else if (strcmp(s, "--flat") == 0) {
            a->flat = true;
        } else if (strcmp(s, "--dry-run") == 0) {
            a->dry_run = true;
        } else if (strcmp(s, "--no-limits") == 0) {
            a->limits.max_total_bytes = 0;
            a->limits.max_entries = 0;
            a->limits.max_ratio = 0;
        } else if (strcmp(s, "--max-size") == 0) {
            NEEDS_VALUE();
            if (!parse_size(value, &a->limits.max_total_bytes))
                return usage("--max-size wants a size like 500M or 2G", a->command);
        } else if (strcmp(s, "--max-entries") == 0) {
            NEEDS_VALUE();
            if (!parse_size(value, &a->limits.max_entries))
                return usage("--max-entries wants a number", a->command);
        } else if (strcmp(s, "--max-ratio") == 0) {
            NEEDS_VALUE();
            uint64_t ratio;
            if (!parse_size(value, &ratio) || ratio > UINT32_MAX)
                return usage("--max-ratio wants a number", a->command);
            a->limits.max_ratio = (uint32_t)ratio;
        } else if (strcmp(s, "--format") == 0) {
            NEEDS_VALUE();
            char probe[32];
            snprintf(probe, sizeof probe, "x.%s", value);
            a->format = kz_format_from_name(probe);
            if (a->format == KZ_FORMAT_UNKNOWN)
                return usage("--format is zip, tar, tar.gz or gz", a->command);
        } else if (strcmp(s, "--level") == 0) {
            NEEDS_VALUE();
            if (value[0] < '0' || value[0] > '9' || value[1] != '\0')
                return usage("--level is 0 to 9", a->command);
            a->level = value[0] - '0';
        } else if (s[0] == '-' && s[1] >= '0' && s[1] <= '9' && s[2] == '\0') {
            a->level = s[1] - '0';
        } else if (strcmp(s, "--replace") == 0) {
            a->replace = true;
        } else if (strcmp(s, "--no-verify") == 0) {
            a->no_verify = true;
        } else if (strcmp(s, "--test-cancel-after") == 0) {
            /* For the tests: cancel as if Esc were pressed past this many
             * bytes (deterministic where a key press can't be). */
            NEEDS_VALUE();
            if (!parse_size(value, &the_ui.cancel_after) || the_ui.cancel_after == 0)
                return usage("--test-cancel-after wants a size", a->command);
        } else if (strcmp(s, "-h") == 0 || strcmp(s, "--help") == 0) {
            help(a->command);
            return 0;
        } else {
            char what[96];
            snprintf(what, sizeof what, "unknown option %s", s);
            return usage(what, a->command);
        }
#undef NEEDS_VALUE
    }
    if (a->archive == NULL)
        return usage("which archive?", a->command);
    return -1;                          /* go on */
}

/* ---------------------------------------------------------- the commands -- */

static int open_archive(const struct args *a, kz_archive **out, struct kz_result *r)
{
    struct kz_open_options o;
    kz_open_options_default(&o);
    o.limits = a->limits;
    o.callbacks = callbacks();
    int status = kz_open(a->archive, &o, out, r);
    if (status != KZ_OK)
        return finish("open", status, r);
    return -1;
}

/* The ENTRY arguments as indices; false (and a message) if one is missing. */
static bool select_entries(const kz_archive *archive, const struct args *a, size_t *indices)
{
    for (size_t i = 0; i < a->item_count; i++) {
        char name[FILE_PATH_MAX];
        strlcpy(name, a->items[i], sizeof name);
        size_t n = strlen(name);
        while (n > 1 && name[n - 1] == '/')
            name[--n] = '\0';
        long at = kz_find(archive, name);
        if (at < 0) {
            say("kondensar: %s: not in %s\n", a->items[i], a->archive);
            return false;
        }
        indices[i] = (size_t)at;
    }
    return true;
}

static int cmd_list(const struct args *a)
{
    kz_archive *archive;
    struct kz_result r;
    bool quiet = the_ui.quiet;
    the_ui.quiet = true;                    /* no progress lines for a listing */
    int status = open_archive(a, &archive, &r);
    the_ui.quiet = quiet;
    if (status >= 0)
        return status;
    size_t count = kz_entry_count(archive);
    uint64_t total = 0, files = 0;
    if (!quiet)
        say("%s, %s:\n", a->archive, kz_format_name(kz_archive_format(archive)));
    for (size_t i = 0; i < count; i++) {
        const struct kz_entry *e = kz_entry_at(archive, i);
        if (quiet) {
            say("%s%s\n", e->name, e->type == KZ_ENTRY_FOLDER ? "/" : "");
            continue;
        }
        char size[24] = "";
        if (e->type == KZ_ENTRY_FILE)
            format_size(e->size, size, sizeof size);
        char when[24] = "                ";
        if (e->modified != 0) {
            struct date_time dt;
            time_from_unix(e->modified, &dt);
            snprintf(when, sizeof when, "%04d-%02u-%02u %02u:%02u", (int)dt.year, dt.month,
                     dt.day, dt.hour, dt.minute);
        }
        char marks[96] = "";
        if (e->type == KZ_ENTRY_SYMLINK || e->type == KZ_ENTRY_HARDLINK) {
            snprintf(marks, sizeof marks, "  [link -> %s]", e->link_target ? e->link_target : "?");
        } else if (e->type == KZ_ENTRY_OTHER) {
            append(marks, sizeof marks, "  [special]");
        }
        if (e->flags & KZ_ENTRY_ENCRYPTED)
            append(marks, sizeof marks, "  [encrypted]");
        if (e->flags & KZ_ENTRY_UNSUPPORTED)
            append(marks, sizeof marks, "  [unsupported]");
        if (e->flags & KZ_ENTRY_UNSAFE)
            append(marks, sizeof marks, "  [unsafe name]");
        say("%10s  %s  %s%s%s\n", size, when, e->name,
               e->type == KZ_ENTRY_FOLDER ? "/" : "", marks);
        if (e->type == KZ_ENTRY_FILE) {
            total += e->size;
            files++;
        }
    }
    if (!quiet) {
        char size[24];
        format_size(total, size, sizeof size);
        say("%lu entries, %lu files, %s\n", (unsigned long)count, (unsigned long)files, size);
    }
    kz_close(archive);
    return KZ_OK;
}

static int cmd_test(const struct args *a)
{
    kz_archive *archive;
    struct kz_result r;
    int status = open_archive(a, &archive, &r);
    if (status >= 0)
        return status;
    static size_t indices[256];
    if (!select_entries(archive, a, indices)) {
        kz_close(archive);
        return KZ_ERR_NOT_FOUND;
    }
    struct kz_callbacks c = callbacks();
    status = kz_test(archive, a->item_count ? indices : NULL, a->item_count, &a->limits, &c, &r);
    kz_close(archive);
    if (status == KZ_OK)
        say("%s is fine.\n", a->archive);
    return finish("tested", status, &r);
}

/* Make FOLDER (and the folders above it) if it isn't there. */
static int make_target(const char *target)
{
    char path[FILE_PATH_MAX];
    if (strlcpy(path, target, sizeof path) >= sizeof path)
        return -ENAMETOOLONG;
    for (char *p = path + 1; ; p++) {
        if (*p == '/' || *p == '\0') {
            char saved = *p;
            *p = '\0';
            int err = dir_create(path);
            if (err < 0 && err != -EEXIST)
                return err;
            *p = saved;
            if (saved == '\0')
                return 0;
        }
    }
}

static int cmd_extract(const struct args *a)
{
    kz_archive *archive;
    struct kz_result r;
    int status = open_archive(a, &archive, &r);
    if (status >= 0)
        return status;
    static size_t indices[256];
    if (!select_entries(archive, a, indices)) {
        kz_close(archive);
        return KZ_ERR_NOT_FOUND;
    }
    const char *target = a->target ? a->target : ".";
    if (a->target != NULL && !a->dry_run) {
        int err = make_target(target);
        if (err < 0) {
            say("kondensar: can't make %s: %s\n", target, error_name(err));
            kz_close(archive);
            return KZ_ERR_IO;
        }
    }
    struct kz_extract_options o;
    kz_extract_options_default(&o);
    o.existing = a->existing;
    o.names = a->strict_names ? KZ_NAME_REFUSE : KZ_NAME_RENAME;
    o.limits = a->limits;
    o.skip_problems = a->skip_bad;
    o.dry_run = a->dry_run;
    o.keep_folders = !a->flat;
    o.callbacks = callbacks();
    status = kz_extract(archive, target, a->item_count ? indices : NULL, a->item_count, &o, &r);
    kz_close(archive);
    if (status != KZ_OK && status != KZ_SKIPPED && the_ui.cancelled)
        status = KZ_ERR_CANCELLED;
    return finish(a->dry_run ? "would extract" : "extracted", status, &r);
}

static int cmd_create(const struct args *a, bool add)
{
    if (a->item_count == 0)
        return usage("what goes in? name files or folders after the archive", a->command);
    struct kz_create_options o;
    kz_create_options_default(&o);
    o.format = a->format;
    o.level = a->level;
    o.verify = !a->no_verify;
    o.replace = a->replace;
    o.callbacks = callbacks();
    struct kz_result r;
    int status = add ? kz_add(a->archive, a->items, a->item_count, &o, &r)
                     : kz_create(a->archive, a->items, a->item_count, &o, &r);
    if (status != KZ_OK && status != KZ_SKIPPED && the_ui.cancelled)
        status = KZ_ERR_CANCELLED;
    if (status == KZ_OK || status == KZ_SKIPPED)
        say("%s: %s%s\n", add ? "updated" : "created", a->archive,
               o.verify ? " (tested)" : "");
    return finish(add ? "added" : "packed", status, &r);
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return help(NULL);
    const char *command = argv[1];
    if (strcmp(command, "help") == 0 || strcmp(command, "-h") == 0 ||
        strcmp(command, "--help") == 0)
        return help(argc > 2 ? argv[2] : NULL);
    /* Apps (install.c): the shell's install, uninstall and apps. */
    if (strcmp(command, "install") == 0 || strcmp(command, "uninstall") == 0 ||
        strcmp(command, "apps") == 0 || strcmp(command, "pack") == 0)
        return kapp_main(argc, argv);
    bool known = strcmp(command, "list") == 0 || strcmp(command, "l") == 0 ||
                 strcmp(command, "test") == 0 || strcmp(command, "t") == 0 ||
                 strcmp(command, "extract") == 0 || strcmp(command, "x") == 0 ||
                 strcmp(command, "create") == 0 || strcmp(command, "c") == 0 ||
                 strcmp(command, "add") == 0 || strcmp(command, "a") == 0;
    if (!known) {
        say("kondensar: no command \"%s\"\n\n", command);
        help(NULL);
        return EXIT_USAGE;
    }
    signal_handle(SIGINT, on_interrupt, 0);

    static struct args a;
    int code = parse(argc, argv, &a);
    if (code >= 0)
        return code;
    switch (command[0]) {
    case 'l': return cmd_list(&a);
    case 't': return cmd_test(&a);
    case 'x':
    case 'e': return cmd_extract(&a);
    case 'c': return cmd_create(&a, false);
    case 'a': return cmd_create(&a, true);
    }
    return EXIT_USAGE;
}

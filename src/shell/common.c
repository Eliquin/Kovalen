/*
 * common.c - shared helpers for the shell commands. See common.h.
 */
#include "shell/common.h"
#include "shell/complete.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "input/tty.h"
#include "lib/line_edit.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "proc/terminal.h"
#include "proc/console_mode.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "drivers/screen.h"
#include "block/block.h"
#include "fs/ext4.h"

/* The console's shell. Terminal windows' are made by shell_terminal_main
 * (shell.c). */
static struct shell_session console_session = { .cwd = "/" };

struct shell_session *shell_session(void)
{
    struct thread *self = thread_current();
    if (self != NULL && self->shell_session != NULL)
        return self->shell_session;
    return &console_session;
}

struct shell_session *shell_console_session(void)
{
    return &console_session;
}

bool shell_window_may_act(const char *command)
{
    struct terminal *terminal = shell_session()->terminal;
    if (terminal == NULL)
        return true;                    /* the console: someone is there */
    struct process *owner = process_find(terminal_owner(terminal));
    bool allowed = owner != NULL && process_in_foreground(owner);
    if (owner != NULL)
        process_put(owner);
    if (!allowed)
        kprintf("%s: not allowed from a window in the background\n", command);
    return allowed;
}

/*
 * The words are written back over the line (a word is never longer than
 * what was typed for it), so `words` point into `line`. The rules are
 * kosh's (user/programs/kosh/parse.h) without its variables and
 * operators, so a line means the same in both shells:
 *   'text'   exactly as written
 *   "text"   \" and \\ stand for " and \, everything else as written
 *   \c       outside quotes: the character c itself (a space, a quote)
 * and quoted and plain parts next to each other are one word:
 * --out="/disk/My files/a.txt" is the one word --out=/disk/My files/a.txt.
 * (Before K655 only a whole word in "double quotes" was kept together:
 * 'single quotes', a quote inside a word and \ were taken as typed.)
 */
int shell_split(char *line, const char **words, int max)
{
    return shell_split_plain(line, words, max, NULL);
}

/*
 * shell_split, and also says whether the last word was typed plainly (no
 * quote and no \ in it): `run` takes a last word "&" as the background
 * only then, so "&", '&', \& and a\ & (the one word "a &") stay arguments.
 */
int shell_split_plain(char *line, const char **words, int max, bool *last_plain)
{
    int count = 0;
    char *r = line, *w = line;
    bool plain = true;
    if (last_plain != NULL)
        *last_plain = false;
    for (;;) {
        while (*r == ' ' || *r == '\t')
            r++;
        if (*r == '\0') {
            if (last_plain != NULL)
                *last_plain = count > 0 && plain;
            return count;
        }
        if (count == max)
            return -1;
        words[count++] = w;
        plain = true;
        while (*r != '\0' && *r != ' ' && *r != '\t') {
            if (*r == '\'' || *r == '"' || (*r == '\\' && r[1] != '\0'))
                plain = false;
            if (*r == '\'') {
                r++;
                while (*r != '\0' && *r != '\'')
                    *w++ = *r++;
                if (*r != '\'')
                    return -1;          /* the quote ' is not closed */
                r++;
            } else if (*r == '"') {
                r++;
                while (*r != '\0' && *r != '"') {
                    if (*r == '\\' && (r[1] == '"' || r[1] == '\\'))
                        r++;
                    *w++ = *r++;
                }
                if (*r != '"')
                    return -1;          /* the quote " is not closed */
                r++;
            } else if (*r == '\\' && r[1] != '\0') {
                r++;
                *w++ = *r++;
            } else {
                *w++ = *r++;
            }
        }
        /* End the word: `w` is at most `r` (nothing written is longer
         * than what was read), so the '\0' lands on a byte already read -
         * the separator, or the line's own '\0'. */
        bool last = *r == '\0';
        *w++ = '\0';
        if (last) {
            if (last_plain != NULL)
                *last_plain = plain;
            return count;
        }
        r++;
    }
}

const char *shell_cwd(void)
{
    return shell_session()->cwd;
}

int shell_set_cwd(const char *path)
{
    char typed[FILE_PATH_MAX], normal[FILE_PATH_MAX];
    int err = shell_path(path, typed);
    /* The folder's real path (links resolved): `pwd` shows where it is,
     * and a link changed later can't move the shell somewhere else. */
    if (err == 0)
        err = vfs_realpath(typed, true, normal);
    struct file_info info;
    if (err == 0)
        err = vfs_stat(normal, &info);
    if (err == 0 && info.type != FILE_TYPE_DIR)
        err = -ENOTDIR;
    if (err == 0) {
        /* Going into a directory needs x on it (as `cd` on Unix). */
        struct cred me = cred_current();
        err = cred_check(&me, &info, ACCESS_EXEC);
    }
    if (err == 0)
        strlcpy(shell_session()->cwd, normal, sizeof shell_session()->cwd);
    return err;
}

int shell_path(const char *typed, char *out)
{
    return vfs_join(shell_session()->cwd, typed, out);
}

static void echo(const char *text, size_t length, void *context)
{
    (void)context;
    console_write(text, length);
}

static void prompt_again(void *context)
{
    (void)context;
    shell_prompt();
}

/* A command line gets Tab completion and the prompt helpers; an answer
 * ("login:", "Delete? (y/n)") only the editing and the history. */
static void read_line(char *line, size_t capacity, bool command)
{
    struct shell_session *session = shell_session();
    const struct line_edit_io io = {
        .write = echo, .context = NULL,
        .complete = command ? shell_complete : NULL,
        .completion = command ? &session->completion : NULL,
        .prompt = command ? prompt_again : NULL,
    };
    struct line_editor editor;
    line_edit_start(&editor, line, capacity, &session->history, &io);
    /* Whatever a program left (raw, no echo, Ctrl+C as a byte), the
     * shell reads with the default mode (proc/console_mode.h). */
    console_mode_reset(console_state_of(session->terminal));
    for (;;) {
        char c;
        if (session->terminal == NULL) {
            c = tty_getc();
        } else if (terminal_read(session->terminal, &c, 1, false) < 0) {
            session->ended = true;      /* the window is gone */
            line[0] = '\0';
            return;
        }
        enum line_edit_result result = line_edit_feed(&editor, c);
        if (result == LINE_EDIT_DONE)
            return;
        /* Ctrl+D on an empty line means nothing to the shell: keep going. */
    }
}

void shell_read_line(char *line, size_t capacity)
{
    read_line(line, capacity, false);
}

void shell_read_command(char *line, size_t capacity)
{
    read_line(line, capacity, true);
}

bool shell_read_secret(char *line, size_t capacity)
{
    struct shell_session *session = shell_session();
    size_t length = 0;
    bool ok = true;
    console_mode_reset(console_state_of(session->terminal));    /* as read_line */
    for (;;) {
        char c;
        if (session->terminal == NULL) {
            c = tty_getc();
        } else if (terminal_read(session->terminal, &c, 1, false) < 0) {
            session->ended = true;
            ok = false;
            break;
        }
        if (c == '\n' || c == '\r')
            break;
        if (c == '\b' || c == 0x7F) {
            if (length > 0)
                length--;
            continue;
        }
        if ((unsigned char)c < 0x20)
            continue;                   /* escape sequences, Tab, ... */
        if (length + 1 < capacity)
            line[length++] = c;
    }
    line[length] = '\0';
    kprintf("\n");
    return ok;
}

uint64_t shell_break_mark(void)
{
    struct terminal *t = shell_session()->terminal;
    return t != NULL ? terminal_interrupts(t) : tty_interrupt_count();
}

bool shell_break_pressed(uint64_t mark)
{
    struct terminal *t = shell_session()->terminal;
    /* A closed window counts as Ctrl+C: nobody is left to wait for. */
    if (t != NULL && terminal_hung_up(t))
        return true;
    return shell_break_mark() != mark;
}

void shell_color(enum shell_color color)
{
    if (shell_session()->terminal != NULL) {
        static const char *const codes[] = {
            [SHELL_GREEN] = "\x1b[92m", [SHELL_RED] = "\x1b[91m",
            [SHELL_WHITE] = "\x1b[97m", [SHELL_GRAY] = "\x1b[0m",
        };
        kprintf("%s", codes[color]);
        return;
    }
    static const uint32_t colors[] = {
        [SHELL_GREEN] = COLOR_GREEN, [SHELL_RED] = COLOR_RED,
        [SHELL_WHITE] = COLOR_WHITE, [SHELL_GRAY] = COLOR_GRAY,
    };
    screen_set_color(colors[color]);
}

/* ------------------------------------------------- saying what happened -- */

void shell_size_text(uint64_t bytes, char *out, size_t size)
{
    static const char *const units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    int unit = 0;
    uint64_t whole = bytes, tenths = 0;
    while (whole >= 1024 && unit < 4) {
        tenths = (whole % 1024) * 10 / 1024;
        whole /= 1024;
        unit++;
    }
    if (unit == 0 || whole >= 100)
        ksnprintf(out, size, "%lu %s", whole, units[unit]);
    else
        ksnprintf(out, size, "%lu.%lu %s", whole, tenths, units[unit]);
}

/* Is `path` the folder `folder` or inside it? */
static bool is_within(const char *path, const char *folder)
{
    size_t n = strlen(folder);
    if (n == 1 && folder[0] == '/')
        return path[0] == '/';
    return strncmp(path, folder, n) == 0 && (path[n] == '/' || path[n] == '\0');
}

bool shell_volume_of(const char *path, char *out)
{
    char where[FILE_PATH_MAX], target[FILE_PATH_MAX];
    struct filesystem *fs;
    size_t best = 0;
    bool found = false;
    for (size_t i = 0; vfs_mount_at_index(i, where, &fs); i++) {
        if (is_within(path, where) && (!found || strlen(where) > best)) {
            best = strlen(where);
            strlcpy(out, where, FILE_PATH_MAX);
            found = true;
        }
    }
    for (size_t i = 0; vfs_bind_at_index(i, where, target); i++) {
        if (is_within(path, where) && (!found || strlen(where) > best)) {
            best = strlen(where);
            strlcpy(out, where, FILE_PATH_MAX);
            found = true;
        }
    }
    return found;
}

/* An ext4 volume's own reason for staying read-only (fs/ext4.h). */
struct ext4_reason {
    char *out;
    size_t size;
};

static int copy_ext4_reason(struct filesystem *fs, void *arg)
{
    struct ext4_reason *r = arg;
    const char *why = fs->type != NULL && strcmp(fs->type, "ext4") == 0
                          ? ext4_why_read_only(fs) : "";
    if (why[0] == '\0')
        return -ENOENT;
    ksnprintf(r->out, r->size, "Kovalen doesn't write this ext4 volume: %s", why);
    return 0;
}

/* Why the volume `path` is on can't be written. */
static void read_only_why(const char *path, char *out, size_t size)
{
    struct fs_info info;
    if (vfs_statfs(path, &info) < 0) {
        strlcpy(out, "it is mounted read-only", size);
        return;
    }
    if (info.device[0] != '\0') {
        char reason[sizeof ((struct block_device *)0)->read_only_reason] = "";
        struct block_device *dev = block_get(info.device);
        bool device_read_only = dev != NULL && dev->read_only;
        if (device_read_only)
            strlcpy(reason, dev->read_only_reason, sizeof reason);
        block_put(dev);
        if (device_read_only) {
            /* The boot's write gates (drivers/usb/msc.c, drivers/nvme.c,
             * drivers/ahci.c): only boot options chosen at the keyboard
             * open them. */
            if (strstr(reason, "usbdisk=rw") != NULL)
                strlcpy(out, "USB disks are read-only in this boot; to write to them, start "
                             "Kovalen with a boot menu entry that writes to USB disks", size);
            else if (strstr(reason, "nvme=rw") != NULL)
                strlcpy(out, "the NVMe SSD is read-only: Kovalen leaves the computer's own "
                             "disk (Windows') as it is", size);
            else if (strstr(reason, "sata=rw") != NULL)
                strlcpy(out, "SATA disks are read-only in this boot (they may hold another "
                             "system); the boot option sata=rw writes to them", size);
            else if (reason[0] != '\0')
                ksnprintf(out, size, "the disk is read-only (%s)", reason);
            else
                strlcpy(out, "the disk is read-only (write-protected?)", size);
            return;
        }
    }
    struct ext4_reason ext4 = { out, size };
    if (strcmp(info.type, "ntfs") == 0)
        strlcpy(out, "Kovalen reads NTFS volumes but doesn't write them", size);
    else if (strcmp(info.type, "ext4") == 0) {
        /* ext4 is written, except what its driver turned down at mount
         * (ext2, ext3, errors, features it doesn't know): it says why. */
        if (vfs_with_filesystem(path, copy_ext4_reason, &ext4) < 0)
            strlcpy(out, "this ext4 volume was mounted read-only ('log problems' says why)",
                    size);
    } else if (strcmp(info.type, "bootfs") == 0)
        strlcpy(out, "it holds the files Kovalen started with, which never change", size);
    else if (strcmp(info.type, "exfat") == 0)
        strlcpy(out, "this exFAT volume uses something Kovalen doesn't write, or wasn't "
                     "unmounted cleanly ('log problems' says which)", size);
    else if (strncmp(info.type, "fat", 3) == 0)     /* fat32, fat16, fat12 */
        strlcpy(out, "the disk refused writes when it was mounted ('log problems' says more)",
                size);
    else
        strlcpy(out, "it is mounted read-only", size);
}

/* `out` = the folder `path` is in ("/" for "/disk"). */
static void parent_of(const char *path, char *out)
{
    strlcpy(out, path, FILE_PATH_MAX);
    char *slash = strrchr(out, '/');
    if (slash == NULL || slash == out)
        strlcpy(out, "/", FILE_PATH_MAX);
    else
        *slash = '\0';
}

/*
 * The missing (or wrong) part of `path`, walking down from /. True with
 * a sentence in `out` when it found one; `whole` says the sentence is
 * about `path` itself.
 */
static bool missing_part(const char *path, char *out, size_t size, bool *whole)
{
    char part[FILE_PATH_MAX];
    size_t length = strlen(path);
    for (size_t i = 1; i <= length; i++) {
        if (path[i] != '/' && path[i] != '\0')
            continue;
        memcpy(part, path, i);
        part[i] = '\0';
        bool last = path[i] == '\0';
        struct file_info info;
        int err = vfs_stat(part, &info);
        if (err == -ENOENT) {
            *whole = last;
            if (vfs_lstat(part, &info) == 0 && info.type == FILE_TYPE_LINK)
                ksnprintf(out, size, "%s is a link to nothing", part);
            else
                ksnprintf(out, size, "there is no %s", part);
            return true;
        }
        if (err == 0 && !last && info.type != FILE_TYPE_DIR) {
            *whole = false;
            ksnprintf(out, size, "%s is a file, not a folder", part);
            return true;
        }
        if (err < 0)
            return false;               /* can't look further: say no more */
    }
    return false;
}

/* Permission denied: whose the place in the way is. */
static void denied_why(const char *path, char *out, size_t size)
{
    struct cred me = cred_current();
    char part[FILE_PATH_MAX], user[16], mode[11];
    struct file_info info;
    /* A folder on the way that may not be entered. */
    size_t length = strlen(path);
    for (size_t i = 1; i < length; i++) {
        if (path[i] != '/')
            continue;
        memcpy(part, path, i);
        part[i] = '\0';
        if (vfs_stat(part, &info) == 0 && info.type == FILE_TYPE_DIR &&
            cred_check(&me, &info, ACCESS_EXEC) < 0) {
            mode_string(info.type, info.mode, mode);
            ksnprintf(out, size, "permission denied: the folder %s is %s's (%s)", part,
                      account_user_name(info.uid, user, sizeof user), mode);
            return;
        }
    }
    /* Else the thing itself, or the folder it would be in. */
    const char *what = path;
    if (vfs_stat(path, &info) < 0) {
        parent_of(path, part);
        what = part;
        if (vfs_stat(part, &info) < 0) {
            strlcpy(out, "permission denied", size);
            return;
        }
    }
    mode_string(info.type, info.mode, mode);
    ksnprintf(out, size, "permission denied: %s%s is %s's (%s)",
              info.type == FILE_TYPE_DIR ? "the folder " : "", what,
              account_user_name(info.uid, user, sizeof user), mode);
}

/* The reason; `it`: call `path` "it" (the line names it already).
 * `whole`: the reason says everything, the path included. */
static void explain(const char *path, int err, char *out, size_t size, bool it, bool *whole)
{
    const char *name = it ? "it" : path;
    char volume[FILE_PATH_MAX];
    *whole = false;
    switch (err) {
    case -ENOENT:
    case -ENOTDIR:
        if (missing_part(path, out, size, whole))
            return;
        if (err == -ENOTDIR)
            ksnprintf(out, size, "%s is not a folder", name);
        else
            strlcpy(out, "not found", size);
        return;
    case -EROFS: {
        char why[160];
        read_only_why(path, why, sizeof why);
        if (shell_volume_of(path, volume))
            ksnprintf(out, size, "%s is read-only: %s", volume, why);
        else
            ksnprintf(out, size, "read-only: %s", why);
        return;
    }
    case -EACCES:
        denied_why(path, out, size);
        return;
    case -ENOSPC: {
        struct fs_info info;
        char free_text[24];
        if (shell_volume_of(path, volume) && vfs_statfs(volume, &info) == 0) {
            shell_size_text(info.free_bytes, free_text, sizeof free_text);
            ksnprintf(out, size, "no room left on %s (%s free)", volume, free_text);
        } else {
            strlcpy(out, "no room left on the disk", size);
        }
        return;
    }
    case -EEXIST:
        *whole = true;
        ksnprintf(out, size, "%s already exists", path);
        return;
    case -EISDIR:
        ksnprintf(out, size, "%s is a folder", name);
        return;
    case -ENOTEMPTY:
        ksnprintf(out, size, "%s is not empty", name);
        return;
    case -EBUSY:
        if (vfs_mounted_at(path) != NULL)
            ksnprintf(out, size, "a volume is mounted at %s", path);
        else
            ksnprintf(out, size, "%s is in use (a program has it open)", name);
        return;
    case -ETXTBSY:
        ksnprintf(out, size, "%s is a program that is running", name);
        return;
    case -ENAMETOOLONG:
        strlcpy(out, "the name or the path is too long", size);
        return;
    case -EIO:
        strlcpy(out, "the disk could not read or write it (an I/O error)", size);
        return;
    case -EXDEV:
        strlcpy(out, "that is on another volume", size);
        return;
    default:
        strlcpy(out, error_name(err), size);
        return;
    }
}

void shell_explain(const char *path, int err, char *out, size_t size)
{
    bool whole;
    explain(path, err, out, size, false, &whole);
}

void shell_fail(const char *command, const char *action, const char *path, int err)
{
    char why[FILE_PATH_MAX + 200];
    bool whole;
    explain(path, err, why, sizeof why, true, &whole);
    if (whole)
        kprintf("%s: %s", command, why);
    else
        kprintf("%s: can't %s %s: %s", command, action, path, why);
    if (err == -EACCES) {
        struct cred me = cred_current();
        if (!cred_is_root(&me))
            kprintf(" (try 'sudo %s ...')", command);
    }
    kprintf("\n");
}

int shell_write_file(const char *command, const char *typed, const char *text, size_t length,
                     bool append, const char *what)
{
    char path[FILE_PATH_MAX];
    struct vfs_file *file;
    int err = shell_path(typed, path);
    if (err < 0) {
        kprintf("%s: %s: %s\n", command, typed, error_name(err));
        return err;
    }
    err = vfs_open(path, FILE_WRITE | FILE_CREATE | (append ? FILE_APPEND : FILE_TRUNCATE),
                   &file);
    if (err == 0) {
        long n = vfs_write(file, text, length);
        if (n >= 0 && (size_t)n != length)
            n = -ENOSPC;
        err = n < 0 ? (int)n : 0;
        vfs_close(file);
    }
    if (err < 0) {
        shell_fail(command, append ? "add to" : "write", path, err);
        return err;
    }
    kprintf("%s %lu byte%s%s to %s\n", append ? "Added" : "Wrote", (uint64_t)length,
            length == 1 ? "" : "s", what, path);
    return 0;
}

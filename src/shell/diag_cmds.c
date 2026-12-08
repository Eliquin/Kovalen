/*
 * diag_cmds.c - `crashes` and `service log NAME`: the lines of the
 * kernel's log that matter when something keeps failing.
 *
 * Both read the log as text: this boot's (the kernel keeps its recent
 * history in memory, lib/klog.h) or, with `previous`, the boot before's
 * file on the system disk - which is what survives a crash that took the
 * machine down. A crash leaves lines like
 *
 *   Program 'desktop' (process 31) crashed: Page fault at draw+0x40 ...
 *   initk: netk: running -> waiting to restart (crashed: exit code 139)
 *   *** KERNEL CRASH *** CPU EXCEPTION 14: Page fault
 *
 * and a service's own output is logged by initk as "NAME: text", its
 * state changes as "initk: NAME: old -> new".
 */
#include "shell/diag_cmds.h"
#include "shell/common.h"
#include "shell/users.h"
#include "fs/logkeep.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/errno.h"

#define CURRENT_MAX  (256u * 1024)
#define PREVIOUS_MAX (4u * 1024 * 1024)
#define LINE_MAX_SHOWN 400

typedef bool (*line_match)(const char *line, size_t length, const void *context);

static bool contains(const char *line, size_t length, const char *part)
{
    size_t n = strlen(part);
    for (size_t i = 0; n <= length && i + n <= length; i++)
        if (memcmp(line + i, part, n) == 0)
            return true;
    return false;
}

static bool crash_line(const char *line, size_t length, const void *context)
{
    (void)context;
    static const char *const words[] = {
        "crashed", "KERNEL CRASH", "waiting to restart", "gave up", "-> broken",
        "panic", "Rescue: THE RESCUE CONSOLE TAKES OVER",
    };
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++)
        if (contains(line, length, words[i]))
            return true;
    return false;
}

static bool service_line(const char *line, size_t length, const void *context)
{
    return contains(line, length, context);         /* " NAME: " */
}

/* Show (when `show`) and count the lines of text that match. */
static unsigned each_line(const char *text, line_match match, const void *context, bool show)
{
    unsigned count = 0;
    for (const char *p = text; *p;) {
        const char *end = p;
        while (*end && *end != '\n')
            end++;
        size_t length = (size_t)(end - p);
        if (length > 0 && match(p, length, context)) {
            if (show && count < LINE_MAX_SHOWN)
                kprintf("%.*s\n", (int)length, p);
            count++;
        }
        p = *end ? end + 1 : end;
    }
    if (show && count > LINE_MAX_SHOWN)
        kprintf("... and %u more\n", count - LINE_MAX_SHOWN);
    return count;
}

/* This boot's log, or the boot before's file: kmalloc'ed, '\0'-ended.
 * NULL (said why) if there is none. */
static char *log_text(bool previous)
{
    if (!previous) {
        char *text = kmalloc(CURRENT_MAX);
        if (text != NULL)
            klog_history_text(text, CURRENT_MAX);
        else
            kprintf("out of memory\n");
        return text;
    }
    char path[FILE_PATH_MAX];
    if (!logkeep_previous_path(path, sizeof path)) {
        kprintf("No system disk, so no log of the boot before.\n");
        return NULL;
    }
    void *data;
    size_t size;
    int err = vfs_read_whole(path, PREVIOUS_MAX, &data, &size);
    if (err < 0) {
        kprintf("%s: %s\n", path, err == -ENOENT ? "none yet" : error_name(err));
        return NULL;
    }
    char *text = kmalloc(size + 1);
    if (text != NULL) {
        memcpy(text, data, size);
        text[size] = '\0';
    }
    kfree(data);
    return text;
}

static bool root_only(const char *command)
{
    if (shell_is_root())
        return true;
    kprintf("%s: only root reads the kernel's log ('sudo %s')\n", command, command);
    return false;
}

unsigned diag_count_crash_lines(const char *text)
{
    return each_line(text, crash_line, NULL, false);
}

unsigned diag_count_service_lines(const char *text, const char *name)
{
    char pattern[64];
    ksnprintf(pattern, sizeof pattern, " %s: ", name);
    return each_line(text, service_line, pattern, false);
}

void cmd_crashes(const char *args)
{
    bool previous = strcmp(args, "previous") == 0;
    if (!previous && *args != '\0') {
        kprintf("Usage: crashes [previous]   programs, services and the kernel crashing,\n"
                "                            in this boot or the boot before\n");
        return;
    }
    if (!root_only("crashes"))
        return;
    char *text = log_text(previous);
    if (text == NULL)
        return;
    unsigned n = each_line(text, crash_line, NULL, true);
    if (n == 0)
        kprintf("Nothing crashed in %s.\n", previous ? "the boot before" : "this boot");
    else
        kprintf("%u line%s. The details: 'log problems'%s.\n", n, n == 1 ? "" : "s",
                previous ? ", 'log previous'" : "");
    kfree(text);
}

void shell_service_log(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[3];
    strlcpy(line, args, sizeof line);
    int count = shell_split(line, words, 3);
    bool previous = count == 2 && strcmp(words[1], "previous") == 0;
    if (count < 1 || (count == 2 && !previous) || count > 2 || strlen(words[0]) > 40) {
        kprintf("Usage: service log NAME [previous]   what a service said and did\n");
        return;
    }
    if (!root_only("service log"))
        return;
    char *text = log_text(previous);
    if (text == NULL)
        return;
    char pattern[64];
    ksnprintf(pattern, sizeof pattern, " %s: ", words[0]);
    if (each_line(text, service_line, pattern, true) == 0)
        kprintf("Nothing from %s in %s ('service list' names the services).\n", words[0],
                previous ? "the boot before's log" : "this boot's log");
    kfree(text);
}

/*
 * complete.c - what Tab offers on the shell's command line. See complete.h.
 *
 * The editor gives us the whole line and where the word being completed
 * starts. The words BEFORE it say what kind of word it is: none - a
 * command; "sudo" - a command again; "run" - a program; anything else - a
 * path. We offer every candidate; the editor keeps those starting with
 * what was typed (line_completion_offer).
 */
#include "shell/complete.h"
#include "shell/common.h"
#include "shell/users.h"
#include "proc/programs.h"
#include "security/apps.h"
#include "abi/security.h"
#include "mm/kheap.h"
#include "fs/vfs.h"
#include "lib/string.h"

/* Entries read from one folder at most: a huge folder must not stall the
 * key press (and the list shows only LINE_COMPLETION_LISTED anyway). */
#define FOLDER_SCAN_MAX 4096

/* The installed apps' names: they start by name, or with `run` (K655). */
static void offer_apps(struct line_completion *c)
{
    struct security_app *list = kmalloc(sizeof *list * APPS_MAX);
    if (list == NULL)
        return;                         /* (nothing offered: no harm) */
    long n = apps_list(list, APPS_MAX);
    for (long i = 0; i < n && i < APPS_MAX; i++)
        line_completion_offer(c, list[i].name, 0, false);
    kfree(list);
}

static void offer_commands(struct line_completion *c)
{
    bool root = shell_is_root();
    for (size_t i = 0; i < shell_command_count(); i++)
        if (shell_command_shown(i, root))
            line_completion_offer(c, shell_command_name(i), 0, false);
    offer_apps(c);
}

static void offer_programs(struct line_completion *c)
{
    for (size_t i = 0; i < program_count(); i++)
        line_completion_offer(c, program_name(i), 0, false);
    offer_apps(c);
}

/* Files and folders: the word's folder part ("docs/", "/disk/", or none:
 * the working directory) is kept, the name after it completed. */
static void offer_paths(struct line_completion *c, bool folders_only)
{
    size_t folder_length = 0;
    for (size_t i = 0; i < c->word_length; i++)
        if (c->word[i] == '/')
            folder_length = i + 1;
    char typed[FILE_PATH_MAX];
    if (folder_length >= sizeof typed)
        return;
    memcpy(typed, c->word, folder_length);
    typed[folder_length] = '\0';

    char folder[FILE_PATH_MAX];
    int err = shell_path(folder_length > 0 ? typed : ".", folder);
    struct vfs_file *dir = NULL;
    if (err == 0)
        err = vfs_open(folder, FILE_READ | FILE_DIRECTORY, &dir);
    if (err < 0)
        return;                         /* no such folder, no permission */

    const char *name_part = c->word + folder_length;
    char text[LINE_HISTORY_WIDTH];
    struct file_entry entry;
    for (int scanned = 0; scanned < FOLDER_SCAN_MAX && vfs_readdir(dir, &entry) == 1;
         scanned++) {
        if (strcmp(entry.name, ".") == 0 || strcmp(entry.name, "..") == 0)
            continue;
        /* Hidden names (".config") only when a '.' was typed. */
        if (entry.name[0] == '.' && name_part[0] != '.')
            continue;
        bool is_folder = entry.type == FILE_TYPE_DIR;
        if (folders_only && !is_folder)
            continue;
        if (folder_length + strlen(entry.name) + 1 >= sizeof text)
            continue;
        memcpy(text, typed, folder_length);
        strlcpy(text + folder_length, entry.name, sizeof text - folder_length);
        line_completion_offer(c, text, folder_length, is_folder);
    }
    vfs_close(dir);
}

void shell_complete(struct line_completion *c, const char *line, size_t word_start,
                    void *context)
{
    (void)context;
    /* The words before this one (at most a few matter). */
    char before[SHELL_LINE_MAX];
    size_t length = word_start < sizeof before ? word_start : sizeof before - 1;
    memcpy(before, line, length);
    before[length] = '\0';
    const char *words[4];
    int count = shell_split(before, words, 4);
    if (count < 0)
        count = 4;                      /* many words, or an open quote */

    if (count == 0 || (count == 1 && strcmp(words[0], "sudo") == 0)) {
        offer_commands(c);
        return;
    }
    if (count == 1 && strcmp(words[0], "run") == 0 && strchr(c->word, '/') == NULL) {
        offer_programs(c);
        return;
    }
    bool folders_only = strcmp(words[0], "cd") == 0 || strcmp(words[0], "rmdir") == 0;
    offer_paths(c, folders_only);
}

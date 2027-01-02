/*
 * json.c - `files --json`: what Files shows, as one JSON object, for
 * programs and agents (docs/AI.md section 3.1: honest, machine-readable
 * state). No window; it reads only and changes nothing, so it has no
 * --preview.
 *
 *   files --json [FOLDER]                 a folder (the working one)
 *   files --json --trash [TRASH]          the Trash, each item with the
 *                                         path it was deleted from
 *   files --json --starred [--settings DIR]   the Starred list
 *   files --json --recent [--settings DIR]    the Recent list
 *   files --json --search TEXT [FOLDER]   every name under FOLDER that
 *                                         contains TEXT (any case)
 *
 * An agent that wants to know what a folder holds should not have to
 * read pixels or drive the window: this gives exactly what the window's
 * list shows, read the same way (listing_load, so the same kinds, the
 * same "Type" words, the same order as the window's default sort by
 * name). The shape follows command.h's contract (versioned: keys are
 * only added within version 1; K551 added "view", "path", "origin",
 * "query", "searched" and "unreadable", and nothing else changed):
 *
 *   {"command":"files","version":1,"view":"folder",
 *    "folder":"/home/ana","volume":{"free":..,"total":..,"read_only":false},
 *    "folders":3,"files":12,"bytes":123456,"truncated":false,
 *    "items":[{"name":"notes.txt","kind":"text","type":"Text document",
 *              "size":12697,"modified":1796378112,"hidden":false,
 *              "read_only":false}, ...],
 *    "errors":[],"ok":true}
 *
 * The other views have the same keys, with "view" saying which:
 *   - "trash": "folder" is the Trash's files folder; each item adds
 *     "origin", the full path it came from (what Restore puts it back
 *     to), or null when its note is missing or damaged. No Trash yet is
 *     an empty one, not an error.
 *   - "starred", "recent": "folder" is null (the paths are from
 *     anywhere); each item adds "path". Paths that are gone are left
 *     out, as the window does. --settings DIR reads the lists from
 *     another settings folder than /config (a test's, or root looking at
 *     someone's /home/NAME/Settings - the kernel decides who may read).
 *   - "search": "folder" is where it searched, "query" the text; each
 *     item adds "path". The walk goes into real folders only (a link is
 *     listed, never followed: no loops), at most SEARCH_DEPTH_MAX deep
 *     and SEARCH_FOLDERS_MAX folders; "searched" counts the folders read,
 *     "unreadable" those it could not (a refusal, a damaged folder), and
 *     "truncated" is true when a limit stopped it early. The counts are
 *     the matches'. Items come in the walk's order: by name, a folder's
 *     matches before those inside its subfolders.
 *
 * A folder of a million entries is not written out whole: at most
 * JSON_ITEMS_MAX items, then "truncated":true (a folder's counts are
 * still the whole folder's). Names come from the disk and are hostile:
 * command.c's json_string escapes quotes, backslashes and control
 * characters and replaces bytes that aren't UTF-8. The kernel decides
 * what may be read; a refusal comes back as an error with its reason
 * (command_fail).
 */
/* Not files.h: its `enum command` (the window's commands) and command.h's
 * `struct command` share C's tag names. */
#include "kovalen.h"
#include "fileops/fileops.h"
#include "command.h"
#include "settings.h"

int files_json(int argc, char **argv);
/* main.c (files.h, which can't be included here): the saved lists. */
#define FILES_SAVED_MAX 32
size_t files_saved_paths(const char *folder, bool recent, char (*out)[FILE_PATH_MAX],
                         size_t max);

#define JSON_ITEMS_MAX      100000
#define SEARCH_DEPTH_MAX    64          /* folders inside folders           */
#define SEARCH_FOLDERS_MAX  100000      /* folders read in one search       */

static const char *kind_word(enum item_kind kind)
{
    switch (kind) {
    case KIND_FOLDER:  return "folder";
    case KIND_IMAGE:   return "image";
    case KIND_PROGRAM: return "program";
    case KIND_TEXT:    return "text";
    case KIND_AUDIO:   return "audio";
    case KIND_VIDEO:   return "video";
    case KIND_SHORTCUT: return "shortcut";
    case KIND_FILE:
    case KIND_COUNT:   break;
    }
    return "file";
}

/* One item, as the window shows it; `path` (not NULL) adds its full
 * path, `trash` (not NULL) its origin in that Trash. */
static void write_item(struct command *c, const struct listing *l, const struct item *it,
                       const char *path, const char *trash)
{
    const char *name = item_name(l, it);
    char type[64], full[FILE_PATH_MAX];
    item_type_text(l, it, type, sizeof type);
    json_object(c, NULL);
    json_string(c, "name", name);
    json_string(c, "kind", kind_word((enum item_kind)it->kind));
    json_string(c, "type", type);
    if (it->kind != KIND_FOLDER)
        json_uint(c, "size", it->size);
    if (it->modified != 0)
        json_int(c, "modified", it->modified);
    else
        json_null(c, "modified");
    json_bool(c, "hidden", item_is_hidden(l, it));      /* as the window greys it */
    json_bool(c, "read_only", (it->attributes & FILE_ATTR_READ_ONLY) != 0);
    if (path != NULL)
        json_string(c, "path", path);
    if (it->kind == KIND_SHORTCUT) {
        /* Where it leads, and what that is now: an agent sees a broken
         * shortcut as broken ("missing"), not as a file. */
        char at[FILE_PATH_MAX], target[FILE_PATH_MAX];
        enum item_kind target_kind = KIND_FILE;
        target[0] = '\0';
        int err = item_path(l, it, at) == 0 ? shortcut_resolve(at, target, &target_kind)
                                            : -ENAMETOOLONG;
        if (err == 0 || err == -ENOENT)
            json_string(c, "target", target);
        else
            json_null(c, "target");
        json_string(c, "target_kind", err == 0 ? kind_word(target_kind)
                                      : err == -ENOENT ? "missing" : "unreadable");
    }
    if (trash != NULL) {
        if (trash_origin(trash, name, full) == 0)
            json_string(c, "origin", full);
        else
            json_null(c, "origin");
    }
    json_end_object(c);
}

static void write_volume(struct command *c, const char *folder)
{
    struct fs_info fs;
    if (fs_info(folder, &fs) != 0)
        return;
    json_object(c, "volume");
    json_uint(c, "free", fs.free_bytes);
    json_uint(c, "total", fs.total_bytes);
    json_bool(c, "read_only", fs.read_only != 0);
    char type[sizeof fs.type + 1];      /* the kernel's; ended here anyway */
    memcpy(type, fs.type, sizeof fs.type);
    type[sizeof fs.type] = '\0';
    json_string(c, "type", type);
    json_end_object(c);
}

/* A whole listing: its counts, then its items. */
static void write_listing(struct command *c, const struct listing *l, bool path,
                          const char *trash)
{
    json_uint(c, "folders", l->folders);
    json_uint(c, "files", l->files);
    json_uint(c, "bytes", l->bytes);
    json_bool(c, "truncated", l->count > JSON_ITEMS_MAX);
    json_array(c, "items");
    for (size_t i = 0; i < l->count && i < JSON_ITEMS_MAX; i++) {
        char full[FILE_PATH_MAX];
        bool named = path && item_path(l, &l->items[i], full) == 0;
        write_item(c, l, &l->items[i], named ? full : NULL, trash);
    }
    json_end_array(c);
}

static void show_folder(struct command *c, const char *folder)
{
    struct listing list;
    memset(&list, 0, sizeof list);
    int err = listing_load(&list, folder);
    if (err < 0) {
        command_fail(c, "list", folder, err);
        return;
    }
    listing_sort(&list, SORT_NAME, false);
    json_string(c, "view", "folder");
    json_string(c, "folder", list.path);
    write_volume(c, folder);
    write_listing(c, &list, false, NULL);
    listing_free(&list);
}

/* `own`: the person's own Trash, which is made on the first delete -
 * before that it is empty, not missing. */
static void show_trash(struct command *c, const char *trash, bool own)
{
    char files[FILE_PATH_MAX];
    int err = trash_files_folder(trash, files);
    if (err < 0) {
        command_fail(c, "find the Trash in", trash, err);
        return;
    }
    struct listing list;
    memset(&list, 0, sizeof list);
    err = listing_load(&list, files);
    if (err == -ENOENT && own) {
        err = 0;
        memset(&list, 0, sizeof list);
    }
    if (err < 0) {
        command_fail(c, "list", files, err);
        return;
    }
    listing_sort(&list, SORT_NAME, false);
    json_string(c, "view", "trash");
    json_string(c, "folder", files);
    write_listing(c, &list, false, trash);
    listing_free(&list);
}

static void show_saved(struct command *c, const char *settings, bool recent)
{
    static char paths[FILES_SAVED_MAX][FILE_PATH_MAX];      /* 128 KiB: off the stack */
    size_t n = files_saved_paths(settings, recent, paths, FILES_SAVED_MAX);
    const char *list_paths[FILES_SAVED_MAX];
    for (size_t i = 0; i < n; i++)
        list_paths[i] = paths[i];
    struct listing list;
    int err = listing_load_paths(&list, recent ? "recent:" : "starred:", list_paths, n);
    if (err < 0) {
        command_fail(c, "list", recent ? "Recent" : "Starred", err);
        return;
    }
    json_string(c, "view", recent ? "recent" : "starred");
    json_null(c, "folder");
    write_listing(c, &list, true, NULL);
    listing_free(&list);
}

/* The search's folders still to read: a stack (depth first), each path
 * malloc'd. */
struct pending {
    char   *path;
    unsigned depth;
};

static char *copy_path(const char *path)
{
    size_t n = strlen(path) + 1;
    char *copy = malloc(n);
    if (copy != NULL)
        memcpy(copy, path, n);
    return copy;
}

static void show_search(struct command *c, const char *root, const char *query)
{
    struct pending *stack = NULL;
    size_t count = 0, capacity = 0;
    uint64_t searched = 0, unreadable = 0, folders = 0, files = 0, bytes = 0, written = 0;
    bool truncated = false, no_memory = false;
    json_string(c, "view", "search");
    json_string(c, "folder", root);
    json_string(c, "query", query);
    json_array(c, "items");
    char *first = copy_path(root);
    if (first == NULL)
        no_memory = true;
    else {
        stack = malloc(16 * sizeof *stack);
        if (stack == NULL) {
            free(first);
            no_memory = true;
        } else {
            capacity = 16;
            stack[count++] = (struct pending){ first, 0 };
        }
    }
    while (count > 0 && !no_memory) {
        struct pending at = stack[--count];
        if (searched >= SEARCH_FOLDERS_MAX) {
            truncated = true;
            free(at.path);
            continue;                   /* the rest are freed below */
        }
        struct listing list;
        memset(&list, 0, sizeof list);
        int err = listing_load(&list, at.path);
        searched++;
        if (err < 0) {
            if (err == -ENOMEM)
                no_memory = true;
            else if (at.depth == 0)
                command_fail(c, "search", at.path, err);
            else
                unreadable++;
            free(at.path);
            continue;
        }
        listing_sort(&list, SORT_NAME, false);
        /* Its matches. */
        for (size_t i = 0; i < list.count; i++) {
            const struct item *it = &list.items[i];
            if (!name_contains(item_name(&list, it), query))
                continue;
            if (it->kind == KIND_FOLDER) {
                folders++;
            } else {
                files++;
                bytes += it->size;
            }
            if (written < JSON_ITEMS_MAX) {
                char full[FILE_PATH_MAX];
                bool named = path_join(at.path, item_name(&list, it), full) == 0;
                write_item(c, &list, it, named ? full : NULL, NULL);
                written++;
            } else {
                truncated = true;
            }
        }
        /* Its folders, pushed last first so the first is read next. */
        for (size_t i = list.count; i-- > 0 && !no_memory;) {
            const struct item *it = &list.items[i];
            if (it->kind != KIND_FOLDER)
                continue;
            if (at.depth + 1 > SEARCH_DEPTH_MAX) {
                truncated = true;
                continue;
            }
            char full[FILE_PATH_MAX];
            if (path_join(at.path, item_name(&list, it), full) < 0) {
                unreadable++;           /* a path too long to name */
                continue;
            }
            if (count == capacity) {
                struct pending *grown = realloc(stack, 2 * capacity * sizeof *stack);
                if (grown == NULL) {
                    no_memory = true;
                    break;
                }
                stack = grown;
                capacity *= 2;
            }
            char *copy = copy_path(full);
            if (copy == NULL) {
                no_memory = true;
                break;
            }
            stack[count++] = (struct pending){ copy, at.depth + 1 };
        }
        listing_free(&list);
        free(at.path);
    }
    for (size_t i = 0; i < count; i++)
        free(stack[i].path);
    free(stack);
    json_end_array(c);
    if (no_memory)
        command_fail(c, "search", root, -ENOMEM);
    json_uint(c, "folders", folders);
    json_uint(c, "files", files);
    json_uint(c, "bytes", bytes);
    json_uint(c, "searched", searched);
    json_uint(c, "unreadable", unreadable);
    json_bool(c, "truncated", truncated);
}

int files_json(int argc, char **argv)
{
    struct command c = {
        .name = "files",
        .usage = "files --json [FOLDER]\n"
                 "       files --json --trash [TRASH]\n"
                 "       files --json --starred|--recent [--settings DIR]\n"
                 "       files --json --search TEXT [FOLDER]",
        .about = "What Files shows, as one JSON object: a folder's items (name, kind, type,\n"
                 "size, time, hidden, read-only) and the volume's room; the Trash with the\n"
                 "path each item came from; the Starred or Recent list; or every name under\n"
                 "FOLDER containing TEXT (any case). FOLDER defaults to the working folder,\n"
                 "TRASH to yours, DIR (the settings) to /config. Reads only.",
        .options = COMMAND_JSON,
    };
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    /* The view, then at most one more word (and --settings DIR). */
    enum { FOLDER, TRASH, STARRED, RECENT, SEARCH } view = FOLDER;
    const char *settings = SETTINGS_FOLDER, *query = NULL, *word = NULL;
    const char *problem = c.json ? NULL : "--json is the only way to call it like this";
    bool saw_view = false, saw_settings = false;
    for (int i = 1; i < argc && problem == NULL; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--trash") == 0 || strcmp(a, "--starred") == 0 ||
            strcmp(a, "--recent") == 0 || strcmp(a, "--search") == 0) {
            if (saw_view) {
                problem = "one view at a time";
                break;
            }
            saw_view = true;
            view = strcmp(a, "--trash") == 0     ? TRASH
                   : strcmp(a, "--starred") == 0 ? STARRED
                   : strcmp(a, "--recent") == 0  ? RECENT
                                                 : SEARCH;
            if (view == SEARCH) {
                if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                    problem = "--search needs the text to look for";
                    break;
                }
                query = argv[++i];
            }
        } else if (strcmp(a, "--settings") == 0) {
            if (saw_settings || i + 1 >= argc) {
                problem = "--settings takes one folder";
                break;
            }
            saw_settings = true;
            settings = argv[++i];
        } else if (a[0] == '-' && a[1] != '\0') {
            problem = "an option it doesn't know";
        } else if (word != NULL) {
            problem = "one folder at a time";
        } else {
            word = a;
        }
    }
    if (problem == NULL && saw_settings && view != STARRED && view != RECENT)
        problem = "--settings goes with --starred or --recent";
    if (problem == NULL && word != NULL && (view == STARRED || view == RECENT))
        problem = "--starred and --recent take no folder";
    char path[FILE_PATH_MAX], settings_path[FILE_PATH_MAX];
    if (problem == NULL && saw_settings) {
        if (command_path(&c, settings, settings_path) < 0)
            return command_end(&c);
        settings = settings_path;
    }
    if (problem != NULL) {
        int code = command_usage(&c, "%s", problem);
        c.status = 1;                   /* the JSON says it failed too */
        command_end(&c);
        return code;
    }
    switch (view) {
    case FOLDER:
    case SEARCH:
        if (command_path(&c, word != NULL ? word : ".", path) < 0)
            return command_end(&c);
        if (view == FOLDER)
            show_folder(&c, path);
        else
            show_search(&c, path, query);
        break;
    case TRASH:
        if (word != NULL) {
            if (command_path(&c, word, path) < 0)
                return command_end(&c);
        } else {
            int err = trash_folder(path);
            if (err < 0) {
                command_fail(&c, "find your Trash (no home folder?)", "~/.Trash", err);
                return command_end(&c);
            }
        }
        show_trash(&c, path, word == NULL);
        break;
    case STARRED:
    case RECENT:
        show_saved(&c, settings, view == RECENT);
        break;
    }
    return command_end(&c);
}

/*
 * json.c - `files --json [FOLDER]`: a folder's contents as one JSON
 * object, for programs and agents (docs/AI.md section 3.1: honest,
 * machine-readable state).
 *
 * An agent that wants to know what a folder holds should not have to
 * read pixels or drive the window: this gives exactly what the window's
 * list shows, read the same way (listing_load, so the same kinds, the
 * same "Type" words, the same order as the window's default sort by
 * name), with no window at all. It reads only; it changes nothing, so it
 * has no --preview. The shape follows command.h's contract (versioned:
 * keys are only added within version 1):
 *
 *   {"command":"files","version":1,
 *    "folder":"/home/ana","volume":{"free":..,"total":..,"read_only":false},
 *    "folders":3,"files":12,"bytes":123456,"truncated":false,
 *    "items":[{"name":"notes.txt","kind":"text","type":"Text document",
 *              "size":12697,"modified":1796378112,"hidden":false,
 *              "read_only":false}, ...],
 *    "errors":[],"ok":true}
 *
 * A folder of a million entries is not written out whole: at most
 * JSON_ITEMS_MAX items, then "truncated":true (the counts are still the
 * whole folder's). Names come from the disk and are hostile: command.c's
 * json_string escapes quotes, backslashes and control characters and
 * replaces bytes that aren't UTF-8. The kernel decides what may be read;
 * a refusal comes back as an error with its reason (command_fail).
 */
/* Not files.h: its `enum command` (the window's commands) and command.h's
 * `struct command` share C's tag names. */
#include "kovalen.h"
#include "fileops/fileops.h"
#include "command.h"

int files_json(int argc, char **argv);

#define JSON_ITEMS_MAX 100000

static const char *kind_word(enum item_kind kind)
{
    switch (kind) {
    case KIND_FOLDER:  return "folder";
    case KIND_IMAGE:   return "image";
    case KIND_PROGRAM: return "program";
    case KIND_TEXT:    return "text";
    case KIND_AUDIO:   return "audio";
    case KIND_VIDEO:   return "video";
    case KIND_FILE:
    case KIND_COUNT:   break;
    }
    return "file";
}

int files_json(int argc, char **argv)
{
    struct command c = {
        .name = "files",
        .usage = "files --json [FOLDER]",
        .about = "What a folder holds, as one JSON object: each item's name, kind, type,\n"
                 "size, time and whether it is hidden or read-only; the volume's room.\n"
                 "FOLDER defaults to the working folder. Reads only.",
        .options = COMMAND_JSON,
    };
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (!c.json || argc > 2) {
        int code = command_usage(&c, argc > 2 ? "one folder at a time"
                                              : "--json is the only way to call it like this");
        c.status = 1;                   /* the JSON says it failed too */
        command_end(&c);
        return code;
    }
    char folder[FILE_PATH_MAX];
    if (command_path(&c, argc == 2 ? argv[1] : ".", folder) < 0)
        return command_end(&c);

    struct listing list;
    memset(&list, 0, sizeof list);
    int err = listing_load(&list, folder);
    if (err < 0) {
        command_fail(&c, "list", folder, err);
        return command_end(&c);
    }
    listing_sort(&list, SORT_NAME, false);

    json_string(&c, "folder", list.path);
    struct fs_info fs;
    if (fs_info(folder, &fs) == 0) {
        json_object(&c, "volume");
        json_uint(&c, "free", fs.free_bytes);
        json_uint(&c, "total", fs.total_bytes);
        json_bool(&c, "read_only", fs.read_only != 0);
        char type[sizeof fs.type + 1];      /* the kernel's; ended here anyway */
        memcpy(type, fs.type, sizeof fs.type);
        type[sizeof fs.type] = '\0';
        json_string(&c, "type", type);
        json_end_object(&c);
    }
    json_uint(&c, "folders", list.folders);
    json_uint(&c, "files", list.files);
    json_uint(&c, "bytes", list.bytes);
    json_bool(&c, "truncated", list.count > JSON_ITEMS_MAX);
    json_array(&c, "items");
    for (size_t i = 0; i < list.count && i < JSON_ITEMS_MAX; i++) {
        const struct item *it = &list.items[i];
        const char *name = item_name(&list, it);
        char type[64];
        item_type_text(&list, it, type, sizeof type);
        json_object(&c, NULL);
        json_string(&c, "name", name);
        json_string(&c, "kind", kind_word((enum item_kind)it->kind));
        json_string(&c, "type", type);
        if (it->kind != KIND_FOLDER)
            json_uint(&c, "size", it->size);
        if (it->modified != 0)
            json_int(&c, "modified", it->modified);
        else
            json_null(&c, "modified");
        json_bool(&c, "hidden", name[0] == '.');
        json_bool(&c, "read_only", (it->attributes & FILE_ATTR_READ_ONLY) != 0);
        json_end_object(&c);
    }
    json_end_array(&c);
    listing_free(&list);
    return command_end(&c);
}

/*
 * drag.c - checking the list of paths a drag carries (protocol.h, "DRAG
 * AND DROP").
 *
 * The same function runs on both sides of the desktop: the desktop
 * checks what the source sent before it shows it to anyone, and the wm
 * library checks what the desktop hands on before the program sees it.
 * Pure: no system calls, so wmtest and the desktop's self-test call it
 * directly with made-up lists.
 */
#include "kovalen.h"
#include "wm/wm.h"

bool wm_drag_may_see(uint32_t source_uid, uint32_t target_uid)
{
    /* K539 final review: the same account only. Root no longer sees
     * every drag: a person's program could otherwise hand its own paths
     * to a window run as administrator (a confused deputy - root Files
     * copying or moving what the person names, with root's rights). */
    return source_uid == target_uid;
}

int wm_drag_path_check(const char *path, size_t length)
{
    if (length == 0 || path[0] != '/')
        return -EINVAL;                 /* relative, or empty */
    if (length >= FILE_PATH_MAX)
        return -ENAMETOOLONG;
    if (length == 1)
        return -EINVAL;                 /* "/" itself: the volumes, not a file */
    if (path[length - 1] == '/')
        return -EINVAL;                 /* "/a/": not canonical */
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)path[i];
        if (c < 0x20 || c == 0x7F)
            return -EINVAL;             /* control characters, '\0' inside */
        if (c != '/')
            continue;
        /* A part starts after this '/': it may not be empty ("//"), "."
         * or "..". */
        const char *part = path + i + 1;
        size_t left = length - i - 1;
        if (left == 0 || part[0] == '/')
            return -EINVAL;
        if (part[0] == '.' && (left == 1 || part[1] == '/'))
            return -EINVAL;
        if (part[0] == '.' && part[1] == '.' && (left == 2 || part[2] == '/'))
            return -EINVAL;
    }
    return 0;
}

int wm_drag_paths_check(const char *data, size_t bytes, size_t count, const char **out)
{
    if (count == 0 || bytes == 0)
        return -EINVAL;
    if (count > WM_DRAG_SHARED_PATHS_MAX || bytes > WM_DRAG_SHARED_BYTES_MAX)
        return -E2BIG;                  /* more than any drag may carry */
    size_t at = 0;
    for (size_t i = 0; i < count; i++) {
        if (at >= bytes)
            return -EINVAL;             /* fewer paths than `count` */
        const char *start = data + at;
        size_t length = 0;
        while (at + length < bytes && start[length] != '\0')
            length++;
        if (at + length == bytes)
            return -EINVAL;             /* the last one has no '\0' */
        int err = wm_drag_path_check(start, length);
        if (err < 0)
            return err;
        if (out != NULL)
            out[i] = start;
        at += length + 1;
    }
    return at == bytes ? 0 : -EINVAL;   /* bytes left over: more than `count` */
}

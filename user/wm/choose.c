/*
 * choose.c - checking the file chooser's messages (choose.h; wm/protocol.h
 * "THE SYSTEM FILE CHOOSER"; TK5a).
 *
 * Shared by the desktop (desktop/portal.c) and the wm library (wm.c), so
 * a program's request, a portal's answer and the desktop's relay are
 * held to one rule. Every input here comes from another process and is
 * hostile until checked; nothing is written outside path[FILE_PATH_MAX].
 */
#ifdef WM_HOST
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "wm/choose.h"

bool wm_path_piece_take(const struct wm_path_piece *m, size_t size, char *path, uint32_t *got)
{
    size_t head = offsetof(struct wm_path_piece, bytes);
    if (size < head || m->length > WM_PATH_PIECE || size < head + m->length ||
        (uint32_t)m->offset + m->length >= FILE_PATH_MAX)
        return false;
    memcpy(path + m->offset, m->bytes, m->length);
    if ((uint32_t)m->offset + m->length > *got)
        *got = (uint32_t)m->offset + m->length;
    return true;
}

bool wm_path_piece_whole(char *path, uint32_t got, uint32_t length)
{
    if (length == 0 || length >= FILE_PATH_MAX || got != length)
        return false;
    path[length] = '\0';
    /* A gap the pieces never filled reads as '\0' (the buffers start
     * zeroed) or as an older answer's bytes; strlen catches the first,
     * and the second is only ever the asker's own earlier path. */
    return strlen(path) == length && path[0] == '/';
}

/* Text in a fixed field: ends inside it, no control characters. */
static bool field_ok(const char *text, size_t capacity)
{
    size_t n = strnlen(text, capacity);
    if (n == capacity)
        return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)text[i] < 0x20 || text[i] == 0x7F)
            return false;
    return true;
}

static bool types_ok(const char *types)
{
    for (const char *p = types; *p != '\0'; p++) {
        bool word = (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9');
        if (!word && !(*p == ' ' && p != types && p[1] != '\0' && p[1] != ' '))
            return false;
    }
    return true;
}

/* A name of root work: an app's (a-z 0-9, then also - and _, at most
 * 63) or an account's (a letter first, at most 31). The kernel checks
 * again with its own rules (session/rootrun.c); this keeps nonsense
 * from reaching the dialog. */
static bool root_name_ok(const char *name, bool account)
{
    size_t n = 0;
    for (; name[n] != '\0'; n++) {
        char c = name[n];
        bool letter = c >= 'a' && c <= 'z', digit = c >= '0' && c <= '9';
        if (n == 0 ? !(letter || (digit && !account))
                   : !(letter || digit || c == '-' || c == '_'))
            return false;
    }
    return n > 0 && n <= (account ? 31u : 63u);
}

static bool root_fields_ok(const struct wm_choose *m)
{
    if (m->types[0] != '\0' || m->option > WM_ROOT_OPTION_DELETE)
        return false;
    switch (m->action) {
    case WM_ROOT_INSTALL_APP:
        return m->name[0] == '\0' && m->option == 0 && m->path_length > 0;
    case WM_ROOT_UNINSTALL_APP:
        return m->path_length == 0 && root_name_ok(m->name, false);
    case WM_ROOT_CREATE_ACCOUNT:
        return m->path_length == 0 && m->option == 0 && root_name_ok(m->name, true);
    case WM_ROOT_DELETE_ACCOUNT:
        return m->path_length == 0 && root_name_ok(m->name, true);
    case WM_ROOT_RUN_PROGRAM:
        /* The command line comes as the start path (its program a full
         * path, so it starts with '/'); the dialog and the kernel judge
         * it. */
        return m->name[0] == '\0' && m->option == 0 && m->path_length > 0;
    default:
        return false;
    }
}

bool wm_choose_fields_ok(const struct wm_choose *m)
{
    if (m->mode < WM_CHOOSE_OPEN || m->mode > WM_CHOOSE_ROOT || m->reserved != 0)
        return false;
    if (m->mode != WM_CHOOSE_ROOT && (m->action != 0 || m->option != 0))
        return false;
    if (!field_ok(m->name, sizeof m->name) || !field_ok(m->types, sizeof m->types) ||
        !types_ok(m->types))
        return false;
    if (strchr(m->name, '/') != NULL || strcmp(m->name, ".") == 0 || strcmp(m->name, "..") == 0)
        return false;
    return m->mode != WM_CHOOSE_ROOT || root_fields_ok(m);
}

/*
 * gates.c - the desktop's trust rules at its message boundary, the pure
 * part (gates.h says why each rule is; audit 15). No desktop state and
 * no system calls: the host check (tests/host/desk_gates_test.c) runs it.
 */
#include "gates.h"

#include <string.h>

#include "abi/errno.h"
#include "abi/input.h"
#include "gfx/font.h"
#include "wm/protocol.h"

/* ---------------------------------------------------------- agents -- */

const char *gates_agent_refusal(uint32_t type)
{
    switch (type) {
    case WM_HELLO:
    case WM_NOTIFY:
    case WM_ISLAND_SET:
    case WM_ISLAND_CLEAR:
    case WM_DESTROY:
    case WM_GET_STATS:
        return NULL;
    case WM_CREATE:
    case WM_PRESENT:
    case WM_FLIP:
    case WM_SET_TITLE:
    case WM_SET_SIZE:
    case WM_SET_CURSOR:
    case WM_FRAME:
    case WM_FULLSCREEN:
    case WM_MENUBAR:
    case WM_MOVE_START:
        return "an agent's program opens no window: an agent acts in a window only "
               "through kui's agent path";
    case WM_LIST_WINDOWS:
    case WM_WATCH_WINDOWS:
        return "an agent's program can't read the person's window list";
    case WM_WINDOW_ACTION:
        return "an agent's program can't steer the person's windows";
    case WM_LOCK:
        return "only the person locks the screen, never an agent";
    case WM_CHOOSE_PATH:
    case WM_CHOOSE:
    case WM_SAVE_FINISH:
        return "the file chooser is the person's: an agent reaches files by its grants";
    case WM_TRAY_SET:
    case WM_TRAY_MENU:
    case WM_TRAY_REMOVE:
        return "an agent's program puts nothing in the tray";
    case WM_DRAG_START:
    case WM_DRAG_START_SHARED:
    case WM_DRAG_DATA:
    case WM_DRAG_ANSWER:
    case WM_DRAG_CANCEL:
        return "drag and drop is the person's";
    case WM_KEY_SEND:
    case WM_DOCK:
    case WM_KEYBOARD_START:
        return "the on-screen keyboard is the person's";
    case WM_MAGNIFY:
        return "the Magnifier is the person's";
    case WM_SNIP:
        return "Snip is the person's";
    default:
        return "an agent's program may send only what is labelled as an agent's";
    }
}

/* --------------------------------------------------------- clients -- */

bool gates_reserved_program(const char *path)
{
    static const char *const programs[] = {
        "/bin/portalk", "/bin/vkeyboard", "/bin/snip", "/bin/magnifier",
    };
    if (path == NULL)
        return false;
    for (size_t i = 0; i < sizeof programs / sizeof programs[0]; i++)
        if (strcmp(path, programs[i]) == 0)
            return true;
    return false;
}

int gates_client_admit(unsigned used, unsigned max, unsigned reserved, bool reserved_program,
                       unsigned same_program, unsigned per_program)
{
    if (used >= max)
        return -ENFILE;
    if (reserved_program)
        return 0;
    if (max - used <= reserved)
        return -ENFILE;                 /* only the system's places are left */
    if (same_program >= per_program)
        return -EMFILE;
    return 0;
}

/* ------------------------------------------------------------ lock -- */

const char *gates_lock_refusal(const struct gates_lock_ask *a)
{
    if (a->agent)
        return "only the person locks the screen, never an agent";
    if (a->uid != a->desktop_uid && a->uid != 0)
        return "only the person's own programs (or root's) may ask";
    if (!a->connected || !a->active)
        return "only the program whose window has the keys may ask";
    if (!a->person_pressed || a->now < a->pressed_at ||
        a->now - a->pressed_at > GATES_LOCK_ASK_MS ||
        (a->unlocked && a->pressed_at <= a->unlocked_at))
        return "the person didn't just ask for it in that program's window";
    if (a->unlocked && a->now - a->unlocked_at < GATES_LOCK_GAP_MS)
        return "asked too soon after the screen was unlocked";
    if (a->asked_before && a->now - a->asked_at < GATES_LOCK_GAP_MS)
        return "asked again too soon";
    return NULL;
}

/* ------------------------------------------------------------ tray -- */

int gates_tray_admit(unsigned free_places, unsigned program_icons, uint32_t uid,
                     uint32_t desktop_uid)
{
    if (uid != desktop_uid && uid != 0)
        return -EPERM;
    if (free_places == 0)
        return -ENOSPC;
    /* A program's second and later icons only beyond the places kept for
     * programs that have none. */
    if (program_icons > 0 && free_places <= GATES_TRAY_KEEP)
        return -ENOSPC;
    return 0;
}

/* ---------------------------------------------------------- asking -- */

bool gates_asking_room(unsigned agents_up, unsigned devices_up, bool device)
{
    return device ? devices_up < GATES_ASKING_DEVICES : agents_up < GATES_ASKING_AGENTS;
}

/* ------------------------------------------------------------ text -- */

size_t gates_clean_text(const char *in, size_t in_size, char *out, size_t size)
{
    if (out == NULL || size == 0)
        return 0;
    /* The C0 controls first: a space each, so a tab or a newline in a
     * title reads as the gap it meant. The bytes are a copy: `in` is the
     * program's message, not ours to change. */
    char plain[512];                    /* the longest field is a tooltip's 96 */
    size_t n = 0;
    if (in != NULL)
        for (; n < in_size && n + 1 < sizeof plain && in[n] != '\0'; n++)
            plain[n] = (uint8_t)in[n] < 0x20 ? ' ' : in[n];
    plain[n] = '\0';
    return gfx_text_safe(plain, n, out, size);
}

/* ------------------------------------------------------------ root -- */

void gates_root_who(char *out, size_t size, bool system, const char *program, const char *path,
                    const char *title)
{
    if (out == NULL || size == 0)
        return;
    const char *name = system || path == NULL || path[0] == '\0' ? program : path;
    if (name == NULL)
        name = "";
    /* The kernel's name first, then the title the program chose: a title
     * can't pose as another program ("evil (Settings)"). */
    if (title != NULL && title[0] != '\0' && (program == NULL || strcmp(title, program) != 0)) {
        size_t a = strlen(name), b = strlen(title);
        if (a + b + 4 <= size) {
            memcpy(out, name, a);
            out[a] = ' ';
            out[a + 1] = '(';
            memcpy(out + a + 2, title, b);
            out[a + 2 + b] = ')';
            out[a + 3 + b] = '\0';
            return;
        }
        /* Too long for both: the name alone, which is the kernel's. */
    }
    size_t a = strlen(name);
    if (a >= size)
        a = size - 1;
    memcpy(out, name, a);
    out[a] = '\0';
}

void gates_root_quiet_key(char *out, size_t size, bool system, const char *path)
{
    if (out == NULL || size == 0)
        return;
    out[0] = '\0';
    if (!system || path == NULL)
        return;                         /* every other program: one shared key */
    size_t a = strlen(path);
    if (a >= size)
        a = size - 1;
    memcpy(out, path, a);
    out[a] = '\0';
}

/* --------------------------------------------------------- backlog -- */

enum gates_tier gates_backlog_tier(const void *message, size_t size, bool has_handle)
{
    const struct wm_header *h = message;
    if (message == NULL || size < sizeof *h)
        return GATES_ORDINARY;
    switch (h->type) {
    case WM_EV_CHOSEN_PATH:
    case WM_EV_CHOSEN:
    case WM_EV_SAVED:
        return GATES_ANSWER;
    case WM_EV_DRAG_OVER:
        return has_handle ? GATES_EDGE : GATES_DROPPABLE;
    case WM_EV_INPUT: {
        const struct wm_ev_input *m = message;
        if (size < sizeof *m)
            return GATES_ORDINARY;
        if (m->event.type == INPUT_EVENT_POINTER) {
            if (m->event.changed == 0 && m->event.wheel == 0 && m->event.hwheel == 0)
                return GATES_DROPPABLE;         /* a move */
            /* A button let go: the program must see it, or a drag in it
             * never ends. */
            return (m->event.changed & ~m->event.buttons) != 0 ? GATES_EDGE : GATES_ORDINARY;
        }
        if (m->event.type == INPUT_EVENT_KEY) {
            if (m->event.action == KEY_ACTION_REPEAT)
                return GATES_DROPPABLE;
            if (m->event.action == KEY_ACTION_RELEASE)
                return GATES_EDGE;              /* or the key stays held */
        }
        return GATES_ORDINARY;
    }
    case WM_EV_FOCUS:
    case WM_EV_VISIBLE:
    case WM_EV_CLOSE:
    case WM_EV_CREATED:
    case WM_EV_FAILED:
    case WM_EV_RESIZE:
    case WM_EV_DROP:
    case WM_EV_DRAG_LEAVE:
    case WM_EV_DRAG_DONE:
    case WM_EV_ACTION_DONE:
    case WM_EV_SNIP:
    case WM_EV_ISLAND:
        return GATES_EDGE;
    default:
        return has_handle ? GATES_EDGE : GATES_ORDINARY;
    }
}

unsigned gates_backlog_limit(enum gates_tier tier, unsigned backlog, unsigned answers,
                             unsigned edges)
{
    switch (tier) {
    case GATES_ANSWER:
        return backlog;
    case GATES_EDGE:
        return backlog - answers;
    case GATES_DROPPABLE:
    case GATES_ORDINARY:
    default:
        return backlog - answers - edges;
    }
}

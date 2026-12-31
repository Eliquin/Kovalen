/*
 * gates.h - the desktop's trust rules at its message boundary, the pure
 * part (gates.c; audit 15).
 *
 * Every rule here is a decision on facts the kernel gave (who sent a
 * message: pid, account, agent, program path, the system flag) or the
 * desktop keeps (its tables, the clock). Pure on purpose: no desktop
 * state, no system calls - so the host check (tests/host/desk_gates_test.c)
 * runs each rule over every edge with the sanitizers, and main.c,
 * tray.c, portal.c and windows.c only gather the facts and act on the
 * answer. A refusal comes back as words naming the rule, for the log
 * (docs/AI.md 3.1: a refusal says which rule decided).
 *
 * The rules:
 *   AGENTS     what a message from an agent's program may ask, request by
 *              request (gates_agent_refusal; docs/AGENTS.md 2.5).
 *   CLIENTS    the connection table: places kept for the system's own
 *              programs, a limit per program (gates_client_admit).
 *   LOCK       who may lock the screen through the desktop (WM_LOCK), and
 *              how often (gates_lock_refusal).
 *   TRAY       who may put an icon in the tray, and how many
 *              (gates_tray_admit).
 *   ASKING     the question windows: agents' and devices' each their own
 *              places (gates_asking_room).
 *   TEXT       titles and tooltips made safe to show (gates_clean_text).
 *   ROOT       how the root dialog names who asks, and its back-off key
 *              (gates_root_who, gates_root_quiet_key).
 *   BACKLOG    which messages for a busy program may use which part of its
 *              backlog (gates_backlog_tier).
 */
#ifndef DESKTOP_GATES_H
#define DESKTOP_GATES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---------------------------------------------------------- agents -- */

/*
 * A message from a process that runs for an AI agent (the kernel's
 * sender_agent on the message; PROCESS_DETAIL_AGENT). An agent's program
 * can't look the desktop up (its lot has no SYS_PORT_LOOKUP), but a port
 * handle can reach it from a person's program (the kernel lets an agent
 * receive one). So the desktop decides per request, allowing only what is
 * labelled or refused for agents further on:
 *   WM_HELLO           a connection (only for what follows)
 *   WM_NOTIFY,         labelled "Agent NAME" (notify.c)
 *   WM_ISLAND_SET/CLEAR
 *   WM_DESTROY         its own windows (it has none: harmless)
 *   WM_GET_STATS       frame statistics, nothing of the person's
 * and refusing the rest - windows (an agent acts in a window only through
 * kui's agent path), the window list (the person's titles), window
 * actions, the screen lock, the file chooser, the tray, drags, the
 * on-screen keyboard, the Magnifier, Snip - and anything unknown.
 * Returns NULL when allowed, else the rule's words. (WM_TRANSFER_* and the
 * portal's own messages are decided before this, in transfers.c and
 * portal.c.)
 */
const char *gates_agent_refusal(uint32_t type);

/* --------------------------------------------------------- clients -- */

/* The system's own programs the desktop starts for the person: the file
 * chooser, the root dialog and every question (portalk), the on-screen
 * keyboard, Snip and the Magnifier. Only these use the places kept back. */
bool gates_reserved_program(const char *path);

/*
 * May a program connect (WM_HELLO)? `used` of `max` places are taken;
 * the last `reserved` are only for a reserved program (above, and only
 * when the kernel says it is a system program the desktop itself
 * started: `reserved_program`); `same_program` connections already come
 * from the same program file (the kernel's path), at most `per_program`
 * of them. 0, -ENFILE (only the kept places are left) or -EMFILE (that
 * program's limit). A reserved program has no per-program limit.
 */
int gates_client_admit(unsigned used, unsigned max, unsigned reserved, bool reserved_program,
                       unsigned same_program, unsigned per_program);

/* ------------------------------------------------------------ lock -- */

/* How soon after an unlock, or after its last lock, a program may lock
 * the screen again. */
#define GATES_LOCK_GAP_MS     10000u
/* The person's press in the asking program's window: this recent. */
#define GATES_LOCK_ASK_MS     2000u

/*
 * WM_LOCK: Settings' "Lock Now". The kernel locks directly only for the
 * desktop, the secure screen or the program in the foreground, never for
 * an agent (src/session/session.c); the desktop relays for programs, so
 * it applies the same rule: not an agent; the person's own account (or
 * root); the asking program's window is the active one and the person
 * pressed a key or a button in the last GATES_LOCK_ASK_MS, after the last
 * unlock; and not within GATES_LOCK_GAP_MS of the last unlock or of the
 * lock this program last asked for (a program can't lock again as fast
 * as the person unlocks). NULL when the lock may go ahead, else the
 * rule's words.
 */
struct gates_lock_ask {
    bool     agent;                 /* the message's sender_agent != 0        */
    uint32_t uid, desktop_uid;      /* the sender's account, the person's     */
    bool     connected;             /* it said hello                          */
    bool     active;                /* ... and its window has the keys        */
    bool     person_pressed;        /* the person has pressed something       */
    uint64_t now, pressed_at;       /* ... at (ms)                            */
    bool     unlocked;              /* the screen was unlocked (lock_exposed) */
    uint64_t unlocked_at;           /* ... at                                 */
    bool     asked_before;          /* this program's lock went ahead before  */
    uint64_t asked_at;              /* ... at                                 */
};
const char *gates_lock_refusal(const struct gates_lock_ask *a);

/* ------------------------------------------------------------ tray -- */

/* Of the tray's places, this many are kept free for programs that have
 * no icon yet: a program's second and later icons wait for room beyond
 * them, so a few programs can't fill the tray for everyone else. */
#define GATES_TRAY_KEEP 8

/*
 * A new tray icon (WM_TRAY_SET for an id the program doesn't have yet):
 * `free_places` of the tray are free, the program has `program_icons`
 * already. Only the person's own programs, or root's (an icon looks like
 * one of the person's indicators). 0, -EPERM (another account) or
 * -ENOSPC (no room for it).
 */
int gates_tray_admit(unsigned free_places, unsigned program_icons, uint32_t uid,
                     uint32_t desktop_uid);

/* ---------------------------------------------------------- asking -- */

/* The question windows up at once: agents' questions (docs/AGENTS.md
 * 2.4) at most GATES_ASKING_AGENTS, the microphone's and the camera's
 * together at most GATES_ASKING_DEVICES - so a stream of agents' questions
 * never keeps the person from answering the app they just opened, nor the
 * other way round. */
#define GATES_ASKING_AGENTS   2
#define GATES_ASKING_DEVICES  2
#define GATES_ASKING_MAX      (GATES_ASKING_AGENTS + GATES_ASKING_DEVICES)

/* Is there room for one more question window of this kind, with
 * `agents_up` agents' and `devices_up` devices' windows up? */
bool gates_asking_room(unsigned agents_up, unsigned devices_up, bool device);

/* ------------------------------------------------------------ text -- */

/*
 * A program's text for the screen - a window's title, a tray icon's
 * tooltip or menu item - into out[size]: control bytes below 0x20 become
 * spaces (a tab in a title is a space, as before), then gfx_text_safe:
 * DEL and C1 controls, invalid UTF-8, the direction controls (U+202E...)
 * and the invisible ones (U+200B...) become U+FFFD, so nothing hides or
 * reorders what the person reads (and what the window list hands Task
 * Manager and agents). `in` is read up to in_size bytes or its '\0'.
 * Never cut inside a character. Returns how many characters were
 * replaced by U+FFFD.
 */
size_t gates_clean_text(const char *in, size_t in_size, char *out, size_t size);

/* ------------------------------------------------------------ root -- */

/*
 * Who the root dialog says asks (portalk's WHO). For a system program
 * (loaded from /bin) its name, as before: "settings (Settings)" with its
 * window's title after it, the kernel's name first. For any other program
 * its whole path, so a copy at ~/apps/settings can't pass for the system's
 * Settings: "/home/ann/apps/settings (Settings)". A title equal to the
 * name, or none, is left out.
 */
void gates_root_who(char *out, size_t size, bool system, const char *program, const char *path,
                    const char *title);

/*
 * The root dialog's back-off key (portal.c ROOT_QUIET): a system program
 * by its path; every other program shares one key, "", so copies of a
 * program under new names can't each start their wait afresh.
 */
void gates_root_quiet_key(char *out, size_t size, bool system, const char *path);

/* --------------------------------------------------------- backlog -- */

/*
 * Which part of a busy program's backlog a message may use (main.c
 * client_send), from the least to the most kept:
 *   DROPPABLE  a pointer move, a key repeat, a drag moving: dropped at
 *              once when the program is busy (the next one says more);
 *   ORDINARY   most messages: the first places;
 *   EDGE       what changes a program's state for good and comes once - a
 *              key's or a button's release, focus, shown or minimized, the
 *              person's close, the answer to a window request, a message
 *              carrying a handle (a new buffer, a drag's paths, a snip):
 *              losing one leaves a key held, a window at its old size or a
 *              close unheard, so these have more room;
 *   ANSWER     the file chooser's answers: the whole backlog (main.c
 *              BACKLOG_ANSWERS).
 */
enum gates_tier { GATES_DROPPABLE, GATES_ORDINARY, GATES_EDGE, GATES_ANSWER };
enum gates_tier gates_backlog_tier(const void *message, size_t size, bool has_handle);

/* The places a message of `tier` may fill in a backlog of `backlog`,
 * keeping `answers` for ANSWER and `edges` more for EDGE. */
unsigned gates_backlog_limit(enum gates_tier tier, unsigned backlog, unsigned answers,
                             unsigned edges);

#endif

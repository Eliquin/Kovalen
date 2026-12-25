/*
 * vk_board.h - the Virtual Keyboard's keys, boards and geometry, and what
 * clicking them sends (the pure part: no windows, no toolkit, no system
 * calls), so the host checks (tests/host/vkeyboard_test.c) and
 * `vkeyboard --selftest` can test every rule of it.
 *
 * A BOARD is a tree of rows, columns, gaps and keys, each with a weight in
 * quarter keys (a letter key is 4 quarters wide). The view (view.c) turns
 * the same tree into the toolkit's rows and columns with GROW weights, and
 * vk_board_place works out where each key lands exactly as the toolkit's
 * layout does (user/kui/layout.c, share(): each child's far edge is the
 * space times the weights so far over all the weights), so the self-test
 * can check the window's keys against the model pixel for pixel, and a
 * test can click a key by where it is.
 *
 * The boards (the owner's pictures, design A and C, December 2026):
 *   floating   function row; the main block; PrtSc/ScrLk/Pause, the
 *              editing keys and the arrows; the number pad if chosen
 *   docked     the main block without the function row (an Fn key gives
 *              F1-F12, Del, Ins and PrtSc), a cluster of Esc, the editing
 *              keys and the arrows; the number pad if chosen
 * An ISO layout (one whose key KEY_102ND types its own: de, fr, uk, es)
 * gets its extra key beside a shorter left Shift, as on its keyboards.
 *
 * WHAT A CLICK SENDS (struct vk_engine): a key press when the button goes
 * down and its release when it comes up. A modifier (Shift, Ctrl, Alt,
 * AltGr, Super) is held for the keys that follow: with sticky keys on,
 * one click holds it for the next key only ("latched") and a double click
 * keeps it until it is clicked again ("locked"); with sticky keys off, a
 * click holds it until it is clicked again. The locks (Caps, Num, Scroll)
 * are pressed and released like any key: the desktop keeps their state.
 * Fn (docked board) is the keyboard's own: it changes what the number row
 * and three keys send and is never sent itself.
 */
#ifndef VK_BOARD_H
#define VK_BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "abi/input.h"

struct keymap;

/* What a key is, for its look and for what a click does. */
enum vk_kind {
    VK_CHAR = 1,        /* types what the layout says (labels from it)       */
    VK_WORD,            /* a named key: Enter, Tab, Esc, Home ...            */
    VK_FKEY,            /* F1-F12                                            */
    VK_MOD,             /* Shift, Ctrl, Alt, AltGr, Super: held for the next  */
    VK_LOCK,            /* Caps, Num, Scroll Lock: a light                    */
    VK_FN,              /* the docked board's Fn: the keyboard's own layer    */
    VK_PAD,             /* the number pad's digits and signs                 */
};

/* A key's drawn sign, for the keys that show one. */
enum vk_icon {
    VK_ICON_NONE = 0,
    VK_ICON_BACKSPACE, VK_ICON_ENTER, VK_ICON_SHIFT, VK_ICON_TAB,
    VK_ICON_LEFT, VK_ICON_RIGHT, VK_ICON_UP, VK_ICON_DOWN,
    VK_ICON_SUPER, VK_ICON_MENU,
};

struct vk_key {
    uint8_t code;                       /* enum key_code                      */
    uint8_t kind;                       /* enum vk_kind                       */
    uint8_t icon;                       /* enum vk_icon                       */
    uint8_t fn_code;                    /* with Fn (docked): sends this; 0 none */
    const char *word;                   /* the label of a named key           */
    const char *name;                   /* the meaning tree's name            */
    const char *fn_word;                /* the label with Fn                  */
    const char *pad_off;                /* a pad key without Num Lock: "Home" */
};

enum vk_node_type { VK_N_ROW = 1, VK_N_COLUMN, VK_N_GAP, VK_N_KEY };

struct vk_node {
    uint8_t  type;                      /* enum vk_node_type                  */
    uint8_t  children;                  /* rows and columns: how many follow  */
    uint16_t weight;                    /* quarter keys along its parent      */
    uint16_t key;                       /* VK_N_KEY: its index in keys[]      */
};

#define VK_NODES_MAX 320
#define VK_KEYS_MAX  140
#define VK_DEPTH_MAX 8

struct vk_board {
    struct vk_node nodes[VK_NODES_MAX]; /* pre-order: a container, then its
                                           children, each with its own        */
    uint32_t node_count;
    struct vk_key keys[VK_KEYS_MAX];
    uint32_t key_count;
    uint16_t width_q, height_q;         /* its size in quarter keys           */
    bool docked, numpad, iso;
    bool broken;                        /* a limit was hit while building:
                                           a programming error (asserted)    */
};

/* Build the floating or docked board, with or without the number pad,
 * for an ANSI or ISO layout (vk_layout_iso). */
void vk_board_build(struct vk_board *b, bool docked, bool numpad, bool iso);
/* Is this layout's keyboard an ISO one (KEY_102ND types something the
 * backslash key doesn't)? */
bool vk_layout_iso(const struct keymap *map);

/* The index of the key with `code` in b (-1: none). */
int vk_board_find(const struct vk_board *b, uint32_t code);

/* A rectangle in pixels (the toolkit's gfx_rect, without the dependency). */
struct vk_rect {
    int32_t x, y, w, h;
};

/* Where each key of b lands in `area` (pixels), as the toolkit lays out
 * the same tree with GROW weights: out[i] for b->keys[i]. */
void vk_board_place(const struct vk_board *b, struct vk_rect area, struct vk_rect *out);
/* The key under (x, y), from places worked out by vk_board_place; -1:
 * none (a gap, or outside). */
int vk_board_hit(const struct vk_board *b, const struct vk_rect *places, int32_t x, int32_t y);

/* ------------------------------------------------------------ labels -- */

/* The modifiers that decide a label: Shift held, AltGr held (on a layout
 * with AltGr), Caps Lock, Num Lock, and the keyboard's Fn. */
struct vk_view_state {
    bool shift, altgr, caps, num, fn;
};

/* What key k shows now, as UTF-8 into out (at least 16 bytes): the main
 * label, and a small second one (the shifted character on a symbol key,
 * a pad key's other use) into small (at least 16 bytes, "" for none).
 * A dead accent shows its accent. */
void vk_key_label(const struct vk_key *k, const struct keymap *map,
                  const struct vk_view_state *v, char *out, char *small);

/* ------------------------------------------------------------ clicks -- */

enum vk_mod_state { VK_OFF = 0, VK_LATCHED, VK_LOCKED };

/* The modifier keys the engine holds, in this order. */
#define VK_MODS 8
extern const uint8_t vk_mod_codes[VK_MODS];
int vk_mod_index(uint32_t code);            /* -1: not a modifier */

/* What the engine wants sent: a key code and KEY_ACTION_*. */
typedef void (*vk_emit_fn)(void *user, uint32_t code, uint32_t action);

struct vk_engine {
    bool    sticky;                     /* latch for one key (else: until
                                           clicked again)                     */
    uint8_t mods[VK_MODS];              /* enum vk_mod_state                  */
    uint8_t fn;                         /* enum vk_mod_state (docked Fn)      */
    uint8_t down;                       /* the key code held down now (0)     */
    vk_emit_fn emit;
    void   *user;
};

void vk_engine_init(struct vk_engine *e, bool sticky, vk_emit_fn emit, void *user);
/* The button went down on key k (double: the second click of a double
 * click), or came up. */
void vk_engine_down(struct vk_engine *e, const struct vk_key *k, bool double_click);
void vk_engine_up(struct vk_engine *e);
/* A held key repeats (the person's key repeat): true if it was sent. */
bool vk_engine_repeat(struct vk_engine *e);
/* Can the key held down repeat (not a modifier, lock or Fn)? */
bool vk_engine_can_repeat(const struct vk_engine *e);
/* Let go of everything (sent as releases). */
void vk_engine_release_all(struct vk_engine *e);
/* The desktop let go of the keys (a refusal, the keys went elsewhere):
 * forget held modifiers that `modifiers` (MOD_*, what the desktop holds
 * for us and the hardware) no longer has, without sending anything. */
void vk_engine_sync(struct vk_engine *e, uint32_t modifiers);
/* Forget everything, sending nothing (the desktop already let go). */
void vk_engine_forget(struct vk_engine *e);
/* MOD_* the engine holds. */
uint32_t vk_engine_modifiers(const struct vk_engine *e);

/* The UTF-8 bytes of a code point (1-4) into out[4]; 0 for an invalid one. */
size_t vk_utf8(uint32_t c, char out[4]);

#endif

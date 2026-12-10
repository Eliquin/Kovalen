/*
 * look.h - the Pantheon look, shared by the desktop's apps.
 *
 * The desktop (panel, flyouts, window frames) is drawn dark and flat, in
 * the style of elementary OS's Pantheon. The apps inside its windows -
 * Settings, Notepad, Calculator, Task Manager - use this small library
 * so they all look the same without each one copying the colours and
 * the controls: one palette, and the common controls drawn from it.
 *
 * WHAT IT IS (and what it is not)
 * Every function here only DRAWS, into a rectangle the app chose, in the
 * state the app says (hovered, pressed, switched on...). The library
 * keeps no state, no list of widgets, no focus: the app decides where
 * its controls are and tests the pointer against the same rectangles it
 * drew them in. That keeps it usable by apps built in very different
 * ways - Settings rebuilds a list of controls on every frame, Notepad
 * repaints only damaged rectangles, the Calculator lays out a grid - and
 * means nothing here can fail or allocate.
 *
 * The one exception is a pair of helpers that answer "what is where"
 * for controls whose inside depends on a value: the scroll bar (where is
 * the thumb?) and the slider (which value is at this x?). They are pure
 * arithmetic on the same numbers the drawing uses.
 *
 * THE LOOK
 * Dark grey surfaces, one step lighter for every layer up (window 0x2C,
 * side panels 0x24, cards 0x33); 1-pixel borders that are barely there;
 * rounded corners; a faint white "pill" under the pointer; white text
 * with two greys for what matters less; and one accent colour, the
 * Kovalen blue, for what is selected, switched on or the default. No
 * gradients, no bevels, no glass.
 *
 * Every control takes a set of LOOK_* state flags (below), so a call
 * reads like the sentence it means:
 *     look_button(s, r, "Save", LOOK_BUTTON_PRIMARY, hover ? LOOK_HOT : 0);
 */
#ifndef LOOK_LOOK_H
#define LOOK_LOOK_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "gfx/gfx.h"
#include "gfx/font.h"

/* ------------------------------------------------------------ palette -- */

#define LOOK_WINDOW         gfx_rgb(0x2C, 0x2C, 0x2C)   /* a window's background  */
#define LOOK_SIDEBAR        gfx_rgb(0x24, 0x24, 0x24)   /* side panels            */
#define LOOK_TOOLBAR        gfx_rgb(0x26, 0x26, 0x26)   /* menu, tool, status bars */
#define LOOK_EDITOR         gfx_rgb(0x1E, 0x1E, 0x1E)   /* text to edit, lists    */
#define LOOK_CARD           gfx_rgb(0x33, 0x33, 0x33)   /* a grouped box          */
#define LOOK_CARD_BORDER    gfx_rgba(0x50, 0x50, 0x50, 0x90)
#define LOOK_DIALOG         gfx_rgb(0x30, 0x30, 0x30)   /* a dialog's box         */
#define LOOK_FLYOUT         gfx_rgba(0x24, 0x24, 0x24, 0xFA)    /* menus, pop-overs */
#define LOOK_SEPARATOR      gfx_rgba(0x80, 0x80, 0x80, 0x50)
#define LOOK_TEXT           gfx_rgb(0xFF, 0xFF, 0xFF)
#define LOOK_TEXT_2         gfx_rgb(0xC5, 0xC5, 0xC5)   /* secondary              */
#define LOOK_TEXT_3         gfx_rgb(0x9A, 0x9A, 0x9A)   /* hints, placeholders    */
#define LOOK_DISABLED       gfx_rgb(0x80, 0x80, 0x80)
#define LOOK_HOVER          gfx_rgba(0xFF, 0xFF, 0xFF, 0x18)    /* the pill        */
#define LOOK_PRESSED        gfx_rgba(0xFF, 0xFF, 0xFF, 0x26)
#define LOOK_ACCENT         gfx_rgb(0x2D, 0x7D, 0xD2)
#define LOOK_ACCENT_HOVER   gfx_rgb(0x3B, 0x8B, 0xE0)
#define LOOK_ACCENT_PRESSED gfx_rgb(0x25, 0x6C, 0xB8)
#define LOOK_SELECTION      gfx_rgba(0x2D, 0x7D, 0xD2, 0xA0)    /* selected text   */
#define LOOK_SELECTION_DIM  gfx_rgba(0xFF, 0xFF, 0xFF, 0x30)    /* ...unfocused    */
#define LOOK_FIELD          gfx_rgba(0x00, 0x00, 0x00, 0x40)    /* text fields     */
#define LOOK_FIELD_BORDER   gfx_rgba(0x80, 0x80, 0x80, 0x60)
#define LOOK_GOOD           gfx_rgb(0x4C, 0xC3, 0x6E)
#define LOOK_WARNING        gfx_rgb(0xF0, 0xB4, 0x3C)
#define LOOK_DANGER         gfx_rgb(0xE5, 0x4B, 0x4B)

/* Corner radii: controls, cards, dialogs. */
#define LOOK_RADIUS         7
#define LOOK_CARD_RADIUS    8
#define LOOK_DIALOG_RADIUS  12

/* ------------------------------------------------------------- states -- */

#define LOOK_HOT        (1u << 0)   /* the pointer is over it                */
#define LOOK_DOWN       (1u << 1)   /* being pressed                         */
#define LOOK_OFF        (1u << 2)   /* disabled                              */
#define LOOK_FOCUS      (1u << 3)   /* has the keyboard (a ring is drawn)    */
#define LOOK_ON         (1u << 4)   /* selected / checked / open             */
#define LOOK_SECRET     (1u << 5)   /* a text field shows dots (passwords)   */

/* --------------------------------------------------------------- fonts -- */

enum look_font {
    LOOK_FONT_SMALL,                /* Sans 11                               */
    LOOK_FONT_NORMAL,               /* Sans 13: nearly everything            */
    LOOK_FONT_BOLD,                 /* Sans 13 semibold                      */
    LOOK_FONT_MEDIUM,               /* Sans 16 semibold: dialog titles       */
    LOOK_FONT_TITLE,                /* Sans 20 semibold: page titles         */
};
const struct gfx_font *look_font(enum look_font which);

/* -------------------------------------------------------------- shapes -- */

/* A grouped box: rounded, one step lighter, a faint edge. */
void look_card(struct gfx_surface *s, struct gfx_rect r);
/* Hairlines between things. */
void look_separator(struct gfx_surface *s, int32_t x, int32_t y, int32_t w);
void look_separator_v(struct gfx_surface *s, int32_t x, int32_t y, int32_t h);
/* The faint white pill under the pointer (nothing unless HOT or DOWN;
 * ON draws it as pressed: an open menu's title, a chosen tab). */
void look_hover(struct gfx_surface *s, struct gfx_rect r, int32_t radius, unsigned flags);
/* The keyboard-focus ring around r. */
void look_focus_ring(struct gfx_surface *s, struct gfx_rect r, int32_t radius);
/* A pop-over / drop-down: near-black, rounded, with a soft shadow. Its
 * shadow reaches outside r: look_flyout_extent(r) is all it touches. */
void look_flyout(struct gfx_surface *s, struct gfx_rect r, int32_t radius);
struct gfx_rect look_flyout_extent(struct gfx_rect r);
/* A check mark centred on (cx, cy), about 10 pixels wide. */
void look_check(struct gfx_surface *s, float cx, float cy, uint32_t color);
/* A small chevron pointing up (0), down (1), left (2) or right (3). */
void look_chevron(struct gfx_surface *s, float cx, float cy, int direction, uint32_t color);

/* ------------------------------------------------------------- buttons -- */

enum look_button_style {
    LOOK_BUTTON_NORMAL,             /* a faint white face, a hairline edge   */
    LOOK_BUTTON_PRIMARY,            /* accent: the default, what Enter does  */
    LOOK_BUTTON_DANGER,             /* red: ends or deletes something        */
    LOOK_BUTTON_FLAT,               /* only a pill when hovered (tool bars)  */
};
/* A button with a centred label (NULL: just the face, for an icon the
 * caller draws). Returns the colour the label is (was) drawn in. */
uint32_t look_button(struct gfx_surface *s, struct gfx_rect r, const char *label,
                     enum look_button_style style, unsigned flags);
/* The width a button needs for its label (normal font, 16 px each side). */
int32_t  look_button_width(const char *label);
#define LOOK_BUTTON_H 30

/* ---------------------------------------------------------- text field -- */

/*
 * A one-line text field: the frame (accent edge when FOCUS), the text
 * with the selection [min(cursor, anchor), max(...)) and, when focused,
 * the caret at `cursor`. A text longer than the field scrolls so the
 * caret shows. `placeholder` (may be NULL) is shown grey when empty.
 * With LOOK_SECRET it shows one dot per character instead of the text
 * (a password). look_field_offset() answers the opposite question: the
 * byte offset of the character edge nearest to pixel x (for a click) -
 * it scrolls the same way, so a click always lands where the text was
 * drawn; look_field_offset_flags() is the same for a field drawn with
 * `flags` (LOOK_SECRET). look_text_offset() is that edge for text drawn
 * in font `f` from x = 0, for a field an app draws itself. What the keys
 * do to such a field is in look/edit.h.
 */
void   look_field(struct gfx_surface *s, struct gfx_rect r, const char *text, size_t length,
                  size_t cursor, size_t anchor, const char *placeholder, unsigned flags);
size_t look_field_offset(struct gfx_rect r, const char *text, size_t length, size_t cursor,
                         int32_t x);
size_t look_field_offset_flags(struct gfx_rect r, const char *text, size_t length,
                               size_t cursor, int32_t x, unsigned flags);
size_t look_text_offset(const struct gfx_font *f, const char *text, size_t length, int32_t x);
#define LOOK_FIELD_H 30

/* ---------------------------------------------- switch, slider, tabs -- */

/* An on/off switch, 40 x 22, right edge at `right`, centred on cy.
 * Returns its rectangle. */
struct gfx_rect look_switch(struct gfx_surface *s, int32_t right, int32_t cy, bool on,
                            unsigned flags);

/*
 * A slider: a thin track across r (centred vertically), filled with the
 * accent up to `permille` (0-1000), and a round knob there. r is also
 * the area that should take clicks: give it some height (24-32 px).
 * look_slider_value_at() is the permille under pixel x (clamped).
 */
void     look_slider(struct gfx_surface *s, struct gfx_rect r, uint32_t permille, unsigned flags);
uint32_t look_slider_value_at(struct gfx_rect r, int32_t x);

/* A tab: a label in a pill, lit when ON (the page shown), with an accent
 * bar under it. */
void look_tab(struct gfx_surface *s, struct gfx_rect r, const char *label, unsigned flags);
/* The background of an entry in a side panel (Settings' categories, the
 * Task Manager's pages): accent when ON, the pill when hovered. The
 * caller draws the icon and the label on it (white works on both). */
void look_nav_item(struct gfx_surface *s, struct gfx_rect r, unsigned flags);

/* ------------------------------------------------------ menu bar, menus -- */

/*
 * A menu bar along the top of a window, with menu titles as flat pills,
 * and drop-down menus in the flyout style. The caller lays out the
 * titles and the items (with these sizes) and tests the pointer.
 */
#define LOOK_MENU_BAR_H      30
#define LOOK_MENU_ROW        28     /* an item                             */
#define LOOK_MENU_SEPARATOR  9      /* a separator line                    */
#define LOOK_MENU_PAD        6      /* inside the flyout, top and bottom   */
#define LOOK_MENU_INDENT     30     /* label start (room for a check mark) */

void look_menu_bar(struct gfx_surface *s, struct gfx_rect r);
/* A title in the bar: HOT = hovered, ON = its menu is open. */
void look_menu_title(struct gfx_surface *s, struct gfx_rect r, const char *label,
                     unsigned flags);
/* The menu's box (a flyout, radius 8). */
void look_menu(struct gfx_surface *s, struct gfx_rect r);
/* One item; `row` is its full width inside the menu, LOOK_MENU_ROW high.
 * `shortcut` (may be NULL) is right-aligned; ON draws a check mark,
 * HOT the pill, OFF greys it out. */
void look_menu_item(struct gfx_surface *s, struct gfx_rect row, const char *label,
                    const char *shortcut, unsigned flags);
/* A separator in a menu: the line in the middle of a LOOK_MENU_SEPARATOR
 * high band starting at y. */
void look_menu_separator(struct gfx_surface *s, int32_t x, int32_t y, int32_t w);

/* ---------------------------------------------------------- scroll bars -- */

/*
 * A slim scroll bar, the modern kind without arrow buttons: a thumb
 * (a pill) on a track that is only visible when the pointer is on it.
 * It shows `visible` of `total` units, starting at `position`. The thumb
 * grows a little under the pointer so it is easy to grab.
 * All the arithmetic is in 64 bits (a total can be millions of pixels).
 */
#define LOOK_SCROLLBAR_SIZE 12

enum look_scroll_part {
    LOOK_SCROLL_NONE,
    LOOK_SCROLL_PAGE_BACK,          /* the track before the thumb           */
    LOOK_SCROLL_PAGE_FORWARD,       /* ...after it                          */
    LOOK_SCROLL_THUMB,
};

struct look_scrollbar {
    struct gfx_rect rect;           /* empty = not shown                    */
    bool     vertical;
    int64_t  total, visible, position;
    enum look_scroll_part hot;      /* under the pointer / pressed          */
    bool     pressed;
};

/* The thumb's rectangle (empty when everything is visible). */
struct gfx_rect       look_scrollbar_thumb(const struct look_scrollbar *sb);
enum look_scroll_part look_scrollbar_hit(const struct look_scrollbar *sb, int32_t x, int32_t y);
/* The position that puts the thumb's start at pixel `at` along the bar. */
int64_t               look_scrollbar_position_at(const struct look_scrollbar *sb, int32_t at);
void                  look_scrollbar_draw(struct gfx_surface *s, const struct look_scrollbar *sb);

/* --------------------------------------------------------------- dialogs -- */

/* Dim everything in r behind a dialog. */
void look_dim(struct gfx_surface *s, struct gfx_rect r);
/* A dialog's box (with its shadow) and its title at the top left, 22 px
 * in. Returns the y below the title. The shadow reaches 24 px around. */
int32_t look_dialog(struct gfx_surface *s, struct gfx_rect box, const char *title);

/* A round coloured badge with a white symbol: what kind of message. */
enum look_badge { LOOK_BADGE_INFO, LOOK_BADGE_WARNING, LOOK_BADGE_ERROR, LOOK_BADGE_QUESTION };
void look_badge(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, enum look_badge kind);

#endif

/*
 * login.h - what the login screen (main.c) and the secure screen
 * (secure.c) share.
 */
#ifndef LOGIN_LOGIN_H
#define LOGIN_LOGIN_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "lib/time.h"         /* struct date_time */
#include "abi/syscall.h"       /* struct login_lock_look */

/* THE BACKDROP (backdrop.c): the desktop picture behind both screens,
 * sharp (the lock screen's curtain, the login screen's first stage) and
 * blurred (both screens' sign-in). The blur is made once per size. */
struct login_backdrop {
    struct gfx_surface sharp;           /* the picture, covering the screen  */
    struct gfx_surface blurred;         /* the same, blurred and darkened    */
    bool               have_sharp, have_blurred;
};
/* The sharp picture from `image` (NULL: the gradient alone), covering
 * `width` x `height`; forgets any blur. False: no memory. */
bool login_backdrop_set(struct login_backdrop *b, const struct gfx_surface *image,
                        int32_t width, int32_t height);
/* ...read from `path` (or DEFAULT_WALLPAPER, or the gradient; main.c). */
bool login_backdrop_load(struct login_backdrop *b, const char *path, int32_t width,
                         int32_t height);
/* Make the blurred one, if not made yet. False: no memory (the sign-in
 * then draws the sharp one, darker). */
bool login_backdrop_blur(struct login_backdrop *b);
void login_backdrop_free(struct login_backdrop *b);
/* The whole screen: the blurred backdrop, or the sharp one lightly shaded. */
void login_draw_backdrop(struct gfx_surface *s, const struct login_backdrop *b, bool blurred);

/* The desktop picture both screens show. */
#define DEFAULT_WALLPAPER "/res/wallpaper.png"

/* Both screens' time-out: this long without a key or a click, the sign-in
 * goes back (the lock screen: to the curtain; the login screen: to its
 * first stage), and what was typed is forgotten. */
#define LOGIN_IDLE_MS 30000

/* THE PALETTE (backdrop.c): the lock screen's colours on the picture, or
 * kui's "High contrast black" (TK9) when the person turns high contrast on
 * from the login screen's accessibility menu. */
struct login_palette {
    bool     high_contrast;
    uint32_t window;                    /* the ground with no picture        */
    uint32_t text, text_dim, alarm;
    uint32_t accent, accent_hot, on_accent, off;    /* the arrow, the avatar */
    uint32_t face, face_hot, edge, ring;            /* buttons, focus ring   */
    uint32_t field, field_edge, avatar_edge;
    uint32_t pill_hot;                  /* a corner item under the pointer   */
    uint32_t flyout, flyout_edge, item_hot, item_hot_text;  /* the menus     */
    uint32_t glyph_dim, track, track_fill, cross;
};
void login_palette_get(struct login_palette *p, bool high_contrast);

/* THE FONTS at a text size (100, 125 or 150 per cent; anything else is
 * 100), as kui scales its own; login_px scales a length with them. */
struct login_fonts {
    uint32_t percent;
    const struct gfx_font *small, *body, *large, *huge, *bold;
};
uint32_t login_text_size(uint32_t percent);
int32_t  login_px(uint32_t percent, int32_t px);
void     login_fonts_get(struct login_fonts *f, uint32_t percent);

/* THE BUTTON (backdrop.c): the login screen's Log in, Restart and Shut
 * down - translucent white on the picture. `ring`: the focus ring. */
#define LOGIN_BUTTON_W    112           /* at 100 %                          */
#define LOGIN_BUTTON_H    34
#define LOGIN_RING_GAP    3
#define LOGIN_BUTTON_TEXT "Log in"
void login_draw_button(struct gfx_surface *s, const struct login_palette *p,
                       const struct gfx_font *font, struct gfx_rect r, const char *text, bool hot,
                       bool ring);
void login_draw_ring(struct gfx_surface *s, const struct login_palette *p, struct gfx_rect r);
/* The whole screen's ground: the backdrop, or (high contrast) plain black. */
void login_draw_ground(struct gfx_surface *s, const struct login_backdrop *b,
                       const struct login_palette *p, bool blurred);

/* THE FACE (face.c; owner, 31 December 2026): what the lock screen's
 * curtain and the login screen's first stage both show on the blurred
 * picture - the day of the week in big, widely spaced capitals (Inter
 * Display Medium), the clock under it (Inter Display Light; hours and
 * minutes only, owner: no seconds) with the full date beneath, and beside
 * it the month's calendar (the month and year, "Mo Tu We" initials from
 * the week start, today in an accent-filled circle, weekends dimmer).
 * One drawer, so both screens look the same and the host tests draw what
 * the screens draw. */
struct login_face_look {
    bool     high_contrast;
    bool     clock_24h;                 /* 14:05, or 2:05 with PM beside it  */
    uint8_t  week_start;                /* ISO weekday: 1, 6 or 7            */
    uint8_t  date_format;               /* SYSTEM_DATE_DMY / MDY / YMD       */
    uint32_t text_size;                 /* 100, 125, 150: the small text     */
};
/* The welcome screen's look (nobody's choices yet): Monday, dmy, 24-hour.
 * The curtain's is the locked person's (LOGIN_SECURE_LOOK). */
void login_face_look_default(struct login_face_look *l, bool high_contrast, uint32_t text_size);
/* The curtain's look from what the kernel gives the secure screen
 * (LOGIN_SECURE_LOOK): the locked person's clock form, week start, date
 * order and high contrast, at 100 % text. Anything not a valid look (the
 * kernel never gives one) is the default look, and false. */
bool login_face_look_from_lock(const struct login_lock_look *given, struct login_face_look *l);
/* Where everything goes for one screen and one day (login_face_layout). */
struct login_face {
    bool     shown;                     /* the time is known and valid       */
    int      faces;                     /* LOGIN_FACES_LARGE, _SMALL, _FALLBACK */
    bool     calendar;                  /* the calendar fits and is drawn    */
    const struct gfx_font *day_font, *clock_font, *ampm_font, *date_font;
    const struct gfx_font *title_font, *initial_font, *number_font, *today_font;
    int32_t  track;                     /* the day word's letter spacing     */
    int32_t  cell_w, cell_h, title_h, head_h;
    int32_t  digits_x, digits_y;        /* the clock's line box, top-left    */
    struct gfx_rect day, clock, date, cal;  /* each part's box               */
    struct gfx_rect clock_area;         /* what a minute's tick redraws      */
    char     day_text[16], clock_text[8], ampm_text[4], date_text[64], month_text[32];
};
enum { LOGIN_FACES_LARGE, LOGIN_FACES_SMALL, LOGIN_FACES_FALLBACK };
/* The lowest y (exclusive) the face may use on a screen, the same for
 * both screens so they look the same: above the curtain's "Press
 * Ctrl+Alt+Del" line and the version corner, and above the welcome
 * screen's Log in button and its focus ring, with a gap. */
int32_t login_face_bottom(int32_t width, int32_t height, uint32_t text_size);
/* Lay the face out for `t` (NULL or not a real date: nothing shown) on a
 * width x height screen. Tried in order until one fits: the large faces
 * with the calendar, the small faces with it, the large without it, the
 * small without it (SMALL SCREENS: the calendar goes first), then the
 * fallback fonts (Sans Bold) when the Display faces are missing. */
void login_face_layout(const struct login_face_look *l, const struct date_time *t,
                       int32_t width, int32_t height, struct login_face *f);
void login_draw_face(struct gfx_surface *s, const struct login_face *f,
                     const struct login_face_look *l, const struct date_time *t);
/* The face's elements as kui's meaning text, each line starting with
 * `indent`; returns the length needed (as snprintf). The day, the time,
 * the date and the calendar with today, in words. */
size_t login_face_meaning(const struct login_face *f, const struct login_face_look *l,
                          const struct date_time *t, const char *indent, char *out,
                          size_t size);
int    login_face_elements(const struct login_face *f);
/* The fixed moment the golden images show: Thursday 31 December 2026,
 * 15:42. */
void   login_face_golden_time(struct date_time *t);
/* THE TICK (no seconds shown: owner, 31 December 2026): how long to wait,
 * from a time whose seconds are `second`, to look at the clock just after
 * the next minute begins. The wall clock is read in whole seconds, so the
 * wait ends a quarter second into the second before the minute, and again
 * every quarter second until the minute has turned: at most four extra
 * looks a minute, and the clock is never more than about 250 ms late. */
uint64_t login_face_tick_ms(unsigned second);

/* THE CURTAIN (face.c): the lock screen before Ctrl+Alt+Del - the blurred
 * picture (High contrast black: plain black), the face, and "Press
 * Ctrl+Alt+Del to unlock". secure.c draws the version corner over it. */
#define LOGIN_CURTAIN_HINT "Press Ctrl+Alt+Del to unlock"
struct login_curtain {
    int32_t  width, height;
    struct login_face_look look;        /* the locked person's               */
    bool     time_known;                /* the clock could be read           */
    struct date_time time;
};
struct gfx_rect login_curtain_hint(int32_t width, int32_t height);
void   login_draw_curtain(struct gfx_surface *s, const struct login_backdrop *b,
                          const struct login_curtain *v, const struct login_face *f);
/* kui's meaning text for the curtain: the face and the hint. */
size_t login_curtain_meaning(const struct login_curtain *v, const struct login_face *f,
                             char *out, size_t size);

/* THE FIRST STAGE (welcome.c; owner, 25 December 2026; the face and the
 * blurred picture, 31 December 2026): the face, the Log in button centred
 * low, and in the bottom-right corner a row of four items - keyboard
 * layout, network, accessibility, power - each opening a small menu.
 * Nothing else. All of it is drawn from this view of the screen's state,
 * so the host tests draw what the screen draws. */
enum login_item {
    LOGIN_ITEM_LOG_IN, LOGIN_ITEM_KEYBOARD, LOGIN_ITEM_NETWORK, LOGIN_ITEM_ACCESS,
    LOGIN_ITEM_POWER, LOGIN_ITEMS
};
enum login_menu {
    LOGIN_MENU_NONE, LOGIN_MENU_KEYBOARD, LOGIN_MENU_NETWORK, LOGIN_MENU_ACCESS, LOGIN_MENU_POWER
};
/* The accessibility menu's rows, and the power menu's. */
enum { LOGIN_ACCESS_HIGH_CONTRAST, LOGIN_ACCESS_TEXT_100, LOGIN_ACCESS_TEXT_125,
       LOGIN_ACCESS_TEXT_150, LOGIN_ACCESS_ROWS };
enum { LOGIN_POWER_RESTART, LOGIN_POWER_SHUT_DOWN, LOGIN_POWER_ROWS };
/* What the network item shows (the panel's rule, netstatus.c). */
enum login_net {
    LOGIN_NET_NONE,                     /* no adapter Kovalen drives        */
    LOGIN_NET_UNPLUGGED,                /* adapters, no cable               */
    LOGIN_NET_LINK_UP,                  /* a cable, no address yet          */
    LOGIN_NET_ONLINE,                   /* wired, with an address           */
    LOGIN_NET_WIFI,                     /* Wi-Fi is the link shown          */
};
#define LOGIN_LAYOUT_MAX 16
#define LOGIN_MESSAGE_MAX 96
struct login_welcome {
    int32_t  width, height;
    uint32_t text_size;                 /* 100, 125, 150                     */
    bool     high_contrast;
    int      focus;                     /* enum login_item: has the keys     */
    bool     ring;                      /* the focus ring shows (a key came) */
    int      hover;                     /* enum login_item, or -1            */
    char     layout[LOGIN_LAYOUT_MAX];  /* "us": the layout in use           */
    struct {
        enum login_net kind;
        bool     wifi_connected, wifi_busy, wifi_failed;
        uint32_t quality;               /* Wi-Fi: 0..100                     */
        char     ssid[48];
        char     wifi_message[80];      /* the kernel's words for its state */
        uint32_t ipv4;                  /* 0: none                           */
        uint32_t speed_mbps;
    } net;
    int      menu;                      /* enum login_menu                   */
    int      menu_focus;                /* the row under the keys, -1: none  */
    int      menu_hover;                /* the row under the pointer, -1     */
    char     message[LOGIN_MESSAGE_MAX];    /* the open menu's last answer   */
    bool     message_is_error;
    /* The face (face.c): the time it shows, in the system's look (nobody's
     * choices yet); time_known false: no face, the rest as before. */
    bool     time_known;
    struct date_time time;
};
struct gfx_rect login_welcome_button(int32_t width, int32_t height, uint32_t text_size);
struct gfx_rect login_item_rect(const struct login_welcome *v, int item);
int             login_item_at(const struct login_welcome *v, int32_t x, int32_t y);
/* The item's name, as a screen reader or an agent reads it. */
void            login_item_name(const struct login_welcome *v, int item, char *out, size_t size);
/* The open menu: its rows (0 for the network's, which only says), where
 * it and each row are, which row is at (x, y) (-1: none; -2: outside the
 * menu), and a row's words and whether it is checked. */
int             login_menu_rows(const struct login_welcome *v);
struct gfx_rect login_menu_rect(const struct login_welcome *v);
struct gfx_rect login_menu_row_rect(const struct login_welcome *v, int row);
int             login_menu_row_at(const struct login_welcome *v, int32_t x, int32_t y);
void            login_menu_row_text(const struct login_welcome *v, int row, char *out,
                                    size_t size);
bool            login_menu_row_checked(const struct login_welcome *v, int row);
/* The network menu's lines, in words (also the network item's name). The
 * network's name and the kernel's words in them are made safe first
 * (gfx_text_safe, K777); LOGIN_WORDS_MAX holds the longest line whole. */
#define LOGIN_WORDS_MAX 256
void            login_network_words(const struct login_welcome *v, char *state, size_t state_size,
                                    char *detail, size_t detail_size);
void login_draw_welcome(struct gfx_surface *s, const struct login_backdrop *b,
                        const struct login_welcome *v);
/* THE MEANING TREE: the first stage as kui's meaning text (kui/meaning.c's
 * format, version 1): one line per element, the controls named, the one
 * with the keys `state=focused`, a chosen row `state=checked`. Returns
 * the length it needed (as snprintf). */
size_t login_welcome_meaning(const struct login_welcome *v, char *out, size_t size);
/* The fixed view the golden images are drawn from: `width` x `height`,
 * text 100 %, layout "us", wired and online (10.0.2.15, 1000 Mb/s), Log
 * in with the keys, no ring, nothing open, at login_face_golden_time. */
void login_welcome_golden_view(struct login_welcome *v, int32_t width, int32_t height);
/* The sign-in's line when the accounts are in memory, with the kernel's
 * reason (LOGIN_FLAG_DISK_*, K1412); NULL when they are kept on a disk. */
const char *login_memory_line(uint32_t flags);
/* The face the first stage shows for `v` (its look and layout): main.c's
 * minute tick redraws only face.clock_area. */
void login_welcome_face(const struct login_welcome *v, struct login_face_look *l,
                        struct login_face *f);

/* THE GOLDEN IMAGES (25 December 2026), checked by `login --selftest` in
 * Kovalen and by tests/host/login_test.c on the host - the same pixels:
 *   FIRST, FIRST_RING  the first stage (login_welcome_golden_view) at
 *                      800 x 600 on the gradient (no picture), without
 *                      and with the focus ring on Log in;
 *   FIRST_HC           the same in high contrast;
 *   BLUR               the host test's fixed 320 x 200 picture blurred
 *                      (the lock screen's blur, as secure.c made it);
 *   CURTAIN            the lock screen's curtain (login_curtain_golden_view,
 *                      31 December 2026) at 800 x 600 on the gradient;
 *   CURTAIN_HC         the same in high contrast;
 *   CURTAIN_150        at 150 % text, at 1920 x 1080 (the calendar's
 *                      cells grow with the text; at 800 x 600 there is
 *                      no calendar and 150 % would draw as 100 %);
 *   CURTAIN_12H        a 12-hour clock, weeks from Sunday, month first;
 *   CURTAIN_SMALL      at 640 x 480, where the calendar is left out.
 * The FIRST images hold the face too (at login_face_golden_time). A
 * change to the look changes them: look at the new pictures (`make
 * login-shots`), then write the numbers the tests print here. */
#define LOGIN_GOLDEN_FIRST      0xc33110daa9c26fafull
#define LOGIN_GOLDEN_FIRST_RING 0x7301678b6e54c5afull
#define LOGIN_GOLDEN_FIRST_HC   0xcf4b7014e2f3e1f6ull
#define LOGIN_GOLDEN_BLUR       0xfbe311347a80be12ull
#define LOGIN_GOLDEN_CURTAIN       0x52d1d8ad2c30d7dcull
#define LOGIN_GOLDEN_CURTAIN_HC    0x1b369c0deb4f5c3full
#define LOGIN_GOLDEN_CURTAIN_150   0x0135e811fa84f853ull
#define LOGIN_GOLDEN_CURTAIN_12H   0x95a71e0177f3f753ull
#define LOGIN_GOLDEN_CURTAIN_SMALL 0x928ebe78d62bfeefull
/* The curtain the golden images show: `width` x `height`, the default
 * look (24-hour, Monday, day first, 100 %), at login_face_golden_time. */
void login_curtain_golden_view(struct login_curtain *v, int32_t width, int32_t height);

/* THE ROOT PROMPT (rootprompt.c; audit 15 r3 F1, owner 31 December 2026,
 * K1400): root's password on the secure screen, never in a window. A card
 * on the blurred picture in the person's theme and text size: who asks
 * (the kernel's name for the program, the title it gave in brackets, the
 * system or not-system mark, an agent's mark), what for, root's password
 * field, Cancel and the job's button. Drawn from this view alone. */
#define LOGIN_ROOT_PRESS "Press Ctrl+Alt+Del to type root's password"
#define LOGIN_ROOT_NOTE "This is Kovalen's secure screen: no program can draw here or see " \
                        "what you type. Root's password is never asked for in a window."
#define LOGIN_LIGHT_THEME "/res/themes/light.theme"
enum { LOGIN_ROOT_FIELD, LOGIN_ROOT_CANCEL, LOGIN_ROOT_OK, LOGIN_ROOT_FOCUSES,
       /* A request that creates an account (K1401): its password, twice,
        * above root's. Tab goes NEW, AGAIN, FIELD, CANCEL, OK. */
       LOGIN_ROOT_NEW = LOGIN_ROOT_FOCUSES, LOGIN_ROOT_AGAIN };
struct kui_theme;
struct login_root_view {
    int32_t  width, height;
    uint32_t text_size;                 /* 100, 125, 150                     */
    bool     high_contrast;
    const struct kui_theme *theme;      /* dark, light or High contrast black */
    const char *program;                /* the kernel's name, or full path   */
    const char *title;                  /* the title it gave ("" none)       */
    bool     system;                    /* a system program                  */
    const char *agent;                  /* the agent's name ("" none)        */
    const char *what;                   /* the job, lines                    */
    const char *action;                 /* the button: "Install", "Run" ...  */
    size_t   typed;                     /* characters in the field (dots)    */
    /* The request creates an account (LOGIN_SECURE_ROOT_NEW_ACCOUNT): its
     * new password, twice, on this screen too (owner, 31 December 2026,
     * K1401); what is typed in each, as dots. */
    bool     new_account;
    size_t   typed_new, typed_again;
    int      focus;                     /* LOGIN_ROOT_FIELD ...              */
    int      hover;                     /* the button under the pointer, -1  */
    bool     ring;                      /* the focus ring shows              */
    /* Ctrl+Alt+Del was pressed on this screen (the kernel says so:
     * LOGIN_SECURE_ROOT_ATTENDED): until then the field is locked and
     * says to press it (owner, 31 December 2026; K1400 review F1). */
    bool     attended;
    bool     checking, caps_lock;
    uint32_t wait_s;                    /* the wait after wrong passwords    */
    uint32_t closes_s;                  /* shown when 1..30: it runs out     */
    char     message[LOGIN_MESSAGE_MAX];
};
struct login_root_layout {
    struct gfx_rect card, title, note, who_label, who_box, who, mark, agent, what_label, what_box, what,
                    field_label, field, line, cancel, ok,
                    new_label, new_field, again_label, again_field;  /* K1401 */
    /* The whole card doesn't fit the screen (K1400 review F8): then it is
     * a short card instead - the title, the note, LOGIN_ROOT_TOO_LONG and
     * Cancel only (`field`, `ok` and the rest empty): no password is
     * offered for a request the person can't read whole. */
    bool too_long;
};
#define LOGIN_ROOT_TOO_LONG "This request is too long to show whole on this screen, so it " \
                            "can't be allowed here. Nothing will be done."
/* Keys before the prompt is armed (K1400 review F5): the secure screen
 * may come up by itself while the person is typing elsewhere, so for
 * LOGIN_ROOT_ARM_MS after it is first drawn no key counts, and a key
 * already held then counts only once it has been let go and pressed
 * again - nothing typed for another window lands in root's field or
 * presses a button. */
/* The next focus after `focus` (Tab; back with Shift+Tab). */
int    login_root_next_focus(const struct login_root_view *v, int focus, bool back);
#define LOGIN_ROOT_ARM_MS 700u          /* = LOGIN_SECURE_ROOT_ARM_MS */
#define LOGIN_ROOT_ARM_KEYS 256u
struct login_root_arm {
    uint64_t armed_at;                  /* uptime; 0: not drawn yet          */
    uint8_t  down[LOGIN_ROOT_ARM_KEYS / 8]; /* presses that counted, still held */
    bool     button;                    /* the left button's press counted   */
};
/* The prompt was drawn at `now` (the first time only). */
void   login_root_arm_start(struct login_root_arm *a, uint64_t now);
/* Does this key event count? `action`: 0 release, 1 press, 2 repeat (the
 * input ABI's KEY_ACTION_*). A release always ends a held key. */
bool   login_root_arm_key(struct login_root_arm *a, uint64_t now, uint16_t key, uint16_t action);
/* The left button went `down` or `up`: does this release make a click?
 * Only once armed, and only if its press came once armed too. */
bool   login_root_arm_button(struct login_root_arm *a, uint64_t now, bool down, bool up);
void   login_root_layout(const struct login_root_view *v, struct login_root_layout *l);
void   login_draw_root(struct gfx_surface *s, const struct login_backdrop *b,
                       const struct login_root_view *v);
/* LOGIN_ROOT_FIELD / _CANCEL / _OK / _NEW / _AGAIN at (x, y), or -1. */
int    login_root_hit(const struct login_root_view *v, int32_t x, int32_t y);
/* "settings (Settings)": the name, then the title in brackets. */
void   login_root_who(const struct login_root_view *v, char *out, size_t size);
/* The line under the field; *alarm when it is a problem. */
void   login_root_line(const struct login_root_view *v, char *out, size_t size, bool *alarm);
/* kui's meaning text for the prompt (docs/AI.md 3.1: named controls). */
size_t login_root_meaning(const struct login_root_view *v, char *out, size_t size);
/* The golden images' view: Settings asking to remove "paint", Ctrl+Alt+Del
 * pressed, five characters typed, the field focused with its ring, 100 %
 * text. */
void   login_root_golden_view(struct login_root_view *v, const struct kui_theme *theme,
                              bool high_contrast, int32_t width, int32_t height);
/* The golden images of the prompt at 800 x 600 on the gradient: dark,
 * light and High contrast black (the numbers the tests print). */
#define LOGIN_GOLDEN_ROOT_DARK  0xcd785e368bcb2a30ull
#define LOGIN_GOLDEN_ROOT_LIGHT 0x455bdf46c2b0a233ull
#define LOGIN_GOLDEN_ROOT_HC    0xd515b40a7653794cull
/* Before Ctrl+Alt+Del (dark, nothing typed, the field locked). */
/* A request that creates an account (K1401): its password twice, then
 * root's (dark, after Ctrl+Alt+Del, all three typed). */
#define LOGIN_GOLDEN_ROOT_CREATE 0x3656b71ababd3faaull
#define LOGIN_GOLDEN_ROOT_LOCKED 0x54d67570e55d823full

/* Which Kovalen this is (version.c), three lines right-aligned at `right`
 * and ending at `bottom`; returns the top of the first line. */
int32_t login_draw_version(struct gfx_surface *s, int32_t right, int32_t bottom);

/* login --secure: the secure screen over the desktop. */
int secure_main(void);

/* THE RANDOMNESS LINE (randomness.c): while the kernel's random generator
 * is not ready, a quiet line under the field and a thin bar to 256 bits. */
struct login_randomness {
    bool     known;             /* the kernel answered HWINFO_RANDOM       */
    bool     ready;
    uint32_t bits, goal;        /* credited so far, of the goal (256)      */
};
extern const char login_randomness_text[];
bool    login_randomness_read(struct login_randomness *out);
bool    login_randomness_shown(const struct login_randomness *r);
/* How much of a bar `width` wide `bits` of `goal` fill (0..width). */
int32_t login_randomness_fill(uint32_t bits, uint32_t goal, int32_t width);
/* The line and the bar, centred at `centre_x` from `y` down (nothing if
 * not shown); returns the y below them. */
struct login_palette;
int32_t login_draw_randomness(struct gfx_surface *s, int32_t centre_x, int32_t y, int32_t width,
                              const struct gfx_font *font, const struct login_randomness *r,
                              const struct login_palette *p);

/* THE SECURE SCREEN'S PICTURES (securedraw.c): what secure.c draws, from
 * a plain view of its state, so the selftest and the host check draw the
 * same. The sign-in and the menu follow the locked person's high
 * contrast (K1424); no stage shows the version (K1443). */
#define LOGIN_SECURE_FIELD_W    300
#define LOGIN_SECURE_FIELD_H    36
#define LOGIN_SECURE_MENU_W     260
#define LOGIN_SECURE_MENU_H     40
#define LOGIN_SECURE_MENU_GAP   10
#define LOGIN_SECURE_ITEMS      3       /* Lock, Sign out, Cancel             */
enum login_secure_draw_stage {
    LOGIN_SECURE_DRAW_CURTAIN, LOGIN_SECURE_DRAW_SIGN_IN, LOGIN_SECURE_DRAW_MENU,
    LOGIN_SECURE_DRAW_LEAVING,
};
struct login_secure_view {
    int32_t  width, height;
    int      stage;                     /* LOGIN_SECURE_DRAW_*                */
    bool     high_contrast;             /* the locked person's (K580)         */
    char     name[32];                  /* who is logged in                   */
    size_t   typed;                     /* SIGN_IN: bytes in the field (dots) */
    bool     checking, caps_lock;
    uint32_t wait_s;                    /* SIGN_IN: seconds until the next try */
    int32_t  shake;                     /* SIGN_IN: the field's offset now    */
    char     message[64];
    char     status[64];                /* LEAVING: "Signing out..."          */
    int      selected, hover;           /* MENU: the keys' and the pointer's  */
    struct login_randomness randomness; /* SIGN_IN: the line under it         */
};
struct login_backdrop;
struct login_curtain;
struct login_face;
/* The whole frame; `curtain` and `face` are the curtain's (CURTAIN only). */
void login_draw_secure(struct gfx_surface *s, const struct login_backdrop *b,
                       const struct login_secure_view *v, const struct login_curtain *curtain,
                       const struct login_face *face);
struct gfx_rect login_secure_field_rect(const struct login_secure_view *v);
struct gfx_rect login_secure_go_rect(const struct login_secure_view *v);
struct gfx_rect login_secure_item_rect(const struct login_secure_view *v, int i);
int  login_secure_item_at(const struct login_secure_view *v, int32_t x, int32_t y);
/* The sign-in's changing part (the field, the line under it, the
 * randomness line): what a key, the wait or the shake redraws (K1441). */
struct gfx_rect login_secure_sign_in_damage(const struct login_secure_view *v);
/* The menu's: its items and the line under them. */
struct gfx_rect login_secure_menu_damage(const struct login_secure_view *v);
void login_secure_golden_view(struct login_secure_view *v, int32_t width, int32_t height,
                              int stage);
/* The golden pictures (800 x 600, on the gradient; tests/host/login_test.c
 * and `login --selftest`): the sign-in with three dots, the menu with Lock
 * chosen and Sign out under the pointer, each normal and high contrast. */
/* The normal two are the pictures secure.c drew before K1424, pixel for
 * pixel (checked against its old drawing code, 1 January 2027). */
/* The password rule (src/lib/password_rule.h, K1435), short enough for
 * the login screen's hint line and the secure screen's 64-byte message;
 * K1481: the screens judge a new password with password_rule_met. */
#include "lib/password_rule.h"
#define LOGIN_PASSWORD_RULE_SHORT "At least 8 characters, and not a common password"
_Static_assert(PASSWORD_MIN_CHARACTERS == 8, "LOGIN_PASSWORD_RULE_SHORT says 8");
/* May `password` be chosen as a new one here? The rule, and not root's
 * built-in "toor" (the kernel and accountk refuse both again). */
static inline bool login_new_password_ok(const char *password)
{
    const char *toor = "toor";              /* (no string.h here: every includer) */
    const char *p = password;
    while (*p != '\0' && *p == *toor) {
        p++;
        toor++;
    }
    return password_rule_met(password) && !(*p == '\0' && *toor == '\0');
}

#define LOGIN_GOLDEN_SECURE_SIGN_IN     0x4b21c6c23602e117ull
#define LOGIN_GOLDEN_SECURE_SIGN_IN_HC  0x262338e8ba472d9full
#define LOGIN_GOLDEN_SECURE_MENU        0x9a6eb69d2d55522dull
#define LOGIN_GOLDEN_SECURE_MENU_HC     0xc233ad747ddd31c1ull

/* The login screen's two stages (main.c). */
enum login_stage { LOGIN_STAGE_FIRST, LOGIN_STAGE_SIGN_IN };

/* WHAT A KEY TYPES (keys.c): the characters one key press puts into a
 * field of the login, lock or secure screen, by kui's rules (right Alt is
 * AltGr, never a shortcut; Ctrl or left Alt types nothing; an accent that
 * didn't combine comes first). Writes 0, 1 or 2 code points to `out`
 * (none for a release) and returns how many. Every field of the three
 * screens types through it, so a password typed here is the one typed in
 * Settings (audit 16, R2-1). */
#define LOGIN_KEY_TEXT_MAX 2
struct input_event;
size_t login_key_text(const struct input_event *e, uint32_t out[LOGIN_KEY_TEXT_MAX]);

/* login --selftest drives the real screen (main.c) without a window:
 * drawing into `s`, which must stay valid until login_screen_end. The
 * events go through the same code a window's do; login_screen_idle is the
 * time-out's check at uptime `now`; login_screen_typed counts the bytes
 * held in every field (name, password, the new one twice). */
struct input_event;
void             login_screen_headless(struct gfx_surface *s);
void             login_screen_key(const struct input_event *e);
void             login_screen_pointer(const struct input_event *e);
void             login_screen_idle(uint64_t now);
enum login_stage login_screen_stage(void);
/* The first stage as it is now (its menu, focus, text size, contrast). */
const struct login_welcome *login_screen_view(void);
const char      *login_screen_said(void);    /* the sign-in's message line */
size_t           login_screen_typed(void);
uint64_t         login_screen_last_input(void);
void             login_screen_end(void);

/* login --selftest (selftest.c): exit 0, or the number of failed checks. */
int login_selftest(void);

#endif

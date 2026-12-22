/*
 * settingsapp.h - the Settings app: what its parts share.
 *
 * Settings is Kovalen's "System Preferences": one window with a sidebar
 * of categories on the left (a search field at the top) and the chosen
 * category's page on the right. It looks like the desktop's Pantheon
 * layout - flat, dark, rounded - and every control on it really does
 * something: it either writes a setting another program reads (the
 * desktop re-reads "desktop" every 2 seconds), or asks the kernel, or
 * runs a shell command for you (see shell.c). What Kovalen can't change
 * from a program is shown read-only, with the way to do it.
 *
 * (The file is not called settings.h: that name is the settings
 * LIBRARY's header, user/include/settings.h, which the app uses too.)
 *
 * THE PARTS
 *   main.c         the window: sidebar, search, the page panel, scrolling,
 *                  keyboard focus, the event loop, background work,
 *                  remembering the page and window size (domain "settings")
 *   widgets.c      the controls: cards, switches, segmented controls,
 *                  buttons, text fields, sliders, a spinner, the icons -
 *                  and the CONTROL LIST and the ANCHORS (below). The
 *                  palette and the common controls' drawing are the
 *                  shared look of the desktop's apps (look/look.h)
 *   model.c        pure computation, no system calls and no drawing:
 *                  search, calendar maths, sizes and durations, network
 *                  numbers, the connection test's verdict, slider scales,
 *                  reading the shell's answers, wallpaper geometry - so
 *                  `settings --selftest` (selftest.c) can check it
 *   shell.c        a shell of our own, out of sight, for what only the
 *                  shell can do: passwords, accounts, the keyboard layout,
 *                  the kernel's version, uninstalling apps
 *   page_*.c       one file per category
 *   page_install.c not a category: the install window of its own,
 *                  `settings --install-app FILE.kapp` (Files' Install)
 *
 * THE CONTROL LIST (immediate mode)
 * Pages don't keep widget objects. Each time a page is drawn, every
 * control it draws is also ADDED to a list: its rectangle, an id and a
 * value (which choice of a group). The pointer and the keyboard are then
 * matched against that list: hovering finds the control under the
 * pointer, a click "activates" (id, value) - the page's activate()
 * decides what that means - and Tab walks the list in drawing order.
 * So a page is just a draw function and an activate function, and what
 * you see is always exactly what you can click.
 *
 * ANCHORS AND THE SEARCH
 * Drawing also leaves ANCHORS: every section heading and every row of a
 * card is listed with its name and where it is. The search looks at each
 * page's keywords (struct page); choosing a result opens the page,
 * scrolls to the anchor of that name and makes it flash - so a search
 * for "mute" lands on the Mute switch, not just on the Sound page.
 *
 * NEVER BLOCKING
 * Anything that may take time runs in small steps between events: a
 * page's work() is called from the event loop when it asked to be, does
 * one short step (load one picture, send one ping, queue some sound) and
 * says when it wants the next. Meanwhile the page shows a spinner and
 * stays usable. The hidden shell is a step machine of the same kind.
 */
#ifndef SETTINGSAPP_H
#define SETTINGSAPP_H

#include "kovalen.h"
#include "settings.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/system.h"
#include "wm/wm.h"
#include "lib/time.h"
#include "system_prefs.h"
#include "look/look.h"
#include "look/edit.h"
#include "appconf.h"

#define APP_TITLE        "Settings"
#define OS_NAME          "Kovalen"

/* ------------------------------------------------------------- model.c -- */

/* Does `text` contain `query`, ignoring ASCII case? Empty matches. */
bool text_contains(const char *text, const char *query);
/* Are a and b the same, ignoring ASCII case? */
bool text_equal(const char *a, const char *b);

/*
 * THE SEARCH. A page's keywords are a '|'-separated list; each is a
 * setting's name as the page shows it ("Brightness"), or "Words=Anchor"
 * for another way to say it that leads to the anchor named after the
 * '=' ("Monitor=Resolution").
 *
 * search_page() looks for `query` in a page: if the page's NAME contains
 * it, that is one hit with no hint (the page itself); otherwise each
 * keyword containing it is a hit (up to `max`), with the words as the
 * hint (shown under the page in the sidebar) and where to jump as the
 * anchor. Returns the number of hits.
 */
#define SEARCH_TEXT_MAX 48
struct search_hit {
    int  page;                      /* filled in by the caller             */
    char hint[SEARCH_TEXT_MAX];     /* "" for the page itself              */
    char anchor[SEARCH_TEXT_MAX];   /* "" = the top of the page            */
};
int search_page(const char *name, const char *keywords, const char *query,
                struct search_hit *out, int max);
/* How well `words` match `query`, for ordering the results: 0 = they
 * start with it ("Speed" for "spe"), 1 = a later word does ("Pointer
 * speed"), 2 = only inside a word ("Wallpaper" for "paper"). */
int search_rank(const char *words, const char *query);

/* 1 = Monday ... 7 = Sunday of the first day of a month (ISO weekdays:
 * the calendar starts its weeks on Monday). */
int  calendar_first_weekday(int32_t year, int month);
/* How many week rows the month needs in a Monday-first grid (4-6). */
int  calendar_rows(int32_t year, int month);
/* The month before / after (year changes at the ends). */
void month_step(int32_t *year, int *month, int delta);

/* "1.5 GB", "512 MB", "12 KB" (powers of 1024, one decimal under 10). */
void format_size(uint64_t bytes, char *out, size_t size);
/* "3 days, 4 hours", "2 hours, 5 minutes", "45 seconds". */
void format_duration(uint64_t ms, char *out, size_t size);
/* Used share of a volume in tenths of a percent (0-1000). */
uint32_t usage_permille(uint64_t total, uint64_t free);
/* "1,234,567": thousands separated, for counters. */
void format_count(uint64_t n, char *out, size_t size);

/* ---- network numbers ---- */

/* "10.0.2.15" (0 gives "none"). */
void format_ipv4(uint32_t address, char *out, size_t size);
/* "52:54:00:12:34:56". */
void format_mac(const uint8_t mac[6], char *out, size_t size);
/* "1 Gb/s, full duplex", "100 Mb/s, half duplex"; 0 Mb/s: "no link". */
void format_link(uint32_t mbps, bool full_duplex, char *out, size_t size);
/* The prefix length of a netmask (255.255.255.0 -> 24), -1 if the mask
 * is not a run of ones followed by zeros. */
int  netmask_bits(uint32_t mask);

/* ---- Wi-Fi (page_wifi.c) ---- */

/* Signal bars, 0-4, from dBm (the same steps as the `wifi` tool). */
int  wifi_bars(int dbm);
/* "WPA2-Personal", "Open", "WPA3-Personal (not supported)"... */
const char *wifi_security_text(uint32_t security);
/* "2.4 GHz" / "5 GHz" / "6 GHz" from a frequency in MHz ("" if unknown). */
const char *wifi_band(uint32_t mhz);
/* Is this a passphrase the kernel takes for WPA2-Personal: 8-63 printable
 * ASCII characters, or exactly 64 hex digits (the key itself)? */
bool wifi_passphrase_ok(const char *text, size_t length);
/* Why not, in words (NULL if it is fine). */
const char *wifi_passphrase_problem(const char *text, size_t length);
/* The scan list as the page shows it: one row per network NAME (an access
 * point heard twice, or two of the same network, is one row: the
 * strongest, with the CURRENT and SAVED flags of any of them), hidden
 * networks (no name) left out, the network in use first, then saved
 * ones, then by signal. Works in place; returns the new count. */
int  wifi_list_tidy(struct net_wifi_bss *list, int count);
/* The priority choices the page offers ("Low", "Normal", "High") as
 * NET_WIFI_KNOWN priorities, and which of them a priority is nearest. */
#define WIFI_PRIORITY_CHOICES 3
extern const uint32_t wifi_priority_values[WIFI_PRIORITY_CHOICES];
int  wifi_priority_choice(uint32_t priority);
/* A failed attempt's reason (NET_WIFI_FAIL_*), in a few words. */
const char *wifi_fail_text(uint32_t reason);

/* "1.1.1.1, 9.9.9.9" (commas, semicolons or spaces between): up to `max`
 * addresses into `out`; returns how many (0 for nothing), or -1 if any
 * word is not a usable server address (not a dotted IPv4 address, or 0,
 * loopback, broadcast or multicast) or there are more than `max`. */
int  dns_list_parse(const char *text, uint32_t *out, int max);

/* What the network is doing, in words, from NET_STATUS: a title
 * ("Connected", "Cable unplugged", ...) and whether it is good news. */
const char *net_state_title(uint32_t state, uint32_t flags, bool *good);

/*
 * THE CONNECTION TEST pings the router a few times, ONE echo per step of
 * the event loop, each waiting at most PING_WAIT_MS (so the window never
 * stops for longer). These functions are its pure part: record() takes
 * one echo's outcome (0 and a round trip, or the error) and says whether
 * to send another; summary() turns the counts into a sentence.
 */
#define PING_ECHOES   4             /* echoes in one test                  */
#define PING_WAIT_MS  100           /* the longest one step may block      */
#define PING_GAP_MS   150           /* between two echoes: the UI runs     */
struct ping_test {
    uint32_t target;                /* who is asked (the router)           */
    int      sent, answered;
    int      last_error;            /* of the last echo that failed (0)    */
    uint32_t rtt_min, rtt_max, rtt_sum;
    bool     running, done;
};
void ping_test_start(struct ping_test *t, uint32_t target);
/* One echo: err 0 with rtt_ms, or the negative error. True if another
 * echo should follow; false when the test is over (t->done). Errors that
 * mean asking again is pointless (no adapter, no cable, no address) end
 * it at once. */
bool ping_test_record(struct ping_test *t, int err, uint32_t rtt_ms);
/* "The router answered 4 of 4 times, in 1 ms on average." and whether
 * that is good news. */
void ping_test_summary(const struct ping_test *t, char *out, size_t size, bool *good);
/* An error of NET_PING, in words. */
const char *net_error_text(int err);

/* ---- slider scales ---- */

/* The pointer speed slider: 25 % at the left end, 100 % in the middle,
 * 400 % at the right - each half even, so "normal" sits in the middle
 * and both slower and faster get half the slider. Rounded to 5 %. */
uint32_t speed_from_permille(uint32_t permille);
uint32_t permille_from_speed(uint32_t speed);

/* Which of `count` choices is `value` (-1: none of them). */
int choice_index(const uint32_t *choices, int count, uint32_t value);

/* Could this be an account name? (the kernel's rule: 1-31 of a-z 0-9 _ -,
 * starting with a letter or _, not a reserved name). The kernel decides
 * in the end; this is for telling the user at once. */
bool account_name_ok(const char *name);

/* Who may read a home folder, from its mode bits (file_stat): "Only you"
 * (and root, who may read everything), "You and your group", "Everyone". */
const char *home_privacy_text(uint32_t mode);

/*
 * Wallpaper geometry, the desktop's own rules (desktop/main.c,
 * paint_wallpaper): which part of an image (*src) goes where on a screen
 * (*dst) for "fill" (cover, cropped), "fit" (all of it, bands beside it)
 * and "stretch". Anything else counts as "fill".
 */
void wallpaper_geometry(int32_t image_w, int32_t image_h, int32_t screen_w, int32_t screen_h,
                        const char *fit, struct gfx_rect *src, struct gfx_rect *dst);

/* ---- reading a shell's output (shell.c) ---- */

/* Remove terminal escape sequences (colours, cursor moves) and carriage
 * returns from text[0..length), in place; returns the new length. A
 * sequence cut off at the end is kept, to be completed by the next read
 * (*pending gets how many bytes at the end are an unfinished one). */
size_t transcript_clean(char *text, size_t length, size_t *pending);

/* What the shell is waiting for, judged by how its output ENDS. */
enum prompt {
    PROMPT_NONE,            /* still working (or printing)                */
    PROMPT_SHELL,           /* "name@kovalen:/dir> " - ready for a command */
    PROMPT_CURRENT,         /* "Current password: " (passwd)              */
    PROMPT_ADMIN,           /* "root's password: " (sudo)                 */
    PROMPT_NEW,             /* "New password: "                           */
    PROMPT_AGAIN,           /* "The same again: "                         */
    PROMPT_OTHER,           /* some other "...password: ": not expected   */
};
enum prompt prompt_at_end(const char *text, size_t length);

/* The shell's answer to the command: the last non-empty line before the
 * final prompt (prompts and echoed input taken out). */
void transcript_answer(const char *text, size_t length, char *out, size_t size);

/* In a command's output, the rest of the line that starts with `label`
 * ("Built:" in "Built:    Dec  4 2026"), spaces trimmed. False if no
 * line starts so. */
bool transcript_field(const char *text, size_t length, const char *label, char *out,
                      size_t size);
/* The kernel's version from `info`'s first line ("Kovalen 0.1-dev (stage
 * 8) - a small ...": "0.1-dev (stage 8)"). False if there is none. */
bool info_version(const char *text, size_t length, char *out, size_t size);

/* ---- installed apps (page_apps.c) ---- */

/* One installed app as the Apps page shows it: the kernel's list
 * (SECURITY_APP_LIST: name, folder, program) and its app.conf (title,
 * version), the folder's size added up in the background. */
struct app_row {
    char     name[APPCONF_NAME_MAX + 1];
    char     title[APPCONF_TITLE_MAX + 1];      /* the name if unreadable  */
    char     version[APPCONF_VERSION_MAX + 1];  /* "" if unreadable        */
    char     program[APPCONF_PROGRAM_MAX + 1];
    char     path[FILE_PATH_MAX];               /* "/InstalledApps/NAME"   */
    uint64_t size;                              /* bytes, when size_known  */
    bool     size_known;
    bool     running;                           /* a program of it is open */
};
/* By title, ignoring case (then by name). */
void app_rows_sort(struct app_row *rows, int count);
/* "hello-window" of "bin/hello-window": what the running program is
 * called in the process list. */
const char *program_base(const char *program);

/* The shell command that removes app `name`: "uninstall NAME --yes",
 * " --delete-data" added if asked, "sudo " in front when not root.
 * False (and "") if `name` is not an app's name (appconf_name_ok) - so
 * nothing else can ever be typed into the shell - or it doesn't fit. */
bool uninstall_command(const char *name, bool delete_data, bool root, char *out, size_t size);
/* How it went, from everything the shell printed for it. */
enum uninstall_result {
    UNINSTALL_DONE,             /* "NAME uninstalled."                    */
    UNINSTALL_WRONG_PASSWORD,   /* sudo: "Wrong password."                */
    UNINSTALL_TOO_MANY_TRIES,   /* sudo: "Too many wrong passwords. ..."  */
    UNINSTALL_NO_APP,           /* "no app of that name is installed"     */
    UNINSTALL_NO_PLACE,         /* "no apps here (files not kept ...)"    */
    UNINSTALL_NOT_ROOT,         /* "only root ..."                        */
    UNINSTALL_FAILED,           /* anything else                          */
};
/* `*data_deleted` (may be NULL): how many homes' AppData/NAME went
 * ("Deleted /home/..." lines), when it was done. */
enum uninstall_result uninstall_verdict(const char *text, size_t length, const char *name,
                                        int *data_deleted);
/* The result in words, for the sheet. */
const char *uninstall_result_text(enum uninstall_result r);

/* ---- installing an app (page_install.c; debt K228) ---- */

/* The shell command that installs the package whose path is in the file
 * `path_file` (`install --path-file`, so the package's own path never
 * goes into a shell line): "install --path-file F --expect NAME --sha256
 * HEX --progress --yes", "sudo " in front when not root. HEX is the
 * SHA-256 of the package as the window read it (K487: the installer
 * refuses other bytes). False (and "") if `path_file` is not absolute or
 * holds anything but A-Z a-z 0-9 / . _ -, or `name` is not an app's
 * name, or `sha256` is not 64 lowercase hex digits, or it doesn't fit. */
bool install_command(const char *path_file, const char *name, const char *sha256, bool root,
                     char *out, size_t size);
/* The last whole "Progress: STAGE [N%]" line the installer printed:
 * true, its stage ("checking", "unpacking", "installing") and percent
 * (-1 when none is given). False if there is none yet. */
bool install_progress(const char *text, size_t length, char *stage, size_t stage_size,
                      int *percent);
/* How it went, from everything the shell printed. */
enum install_result {
    INSTALL_DONE,               /* "TITLE VERSION installed. Start it ..." */
    INSTALL_UPDATED,            /* "... updated. Start it ..."            */
    INSTALL_WRONG_PASSWORD,     /* sudo: "Wrong password."                */
    INSTALL_TOO_MANY_TRIES,     /* sudo: "Too many wrong passwords. ..."  */
    INSTALL_NO_PLACE,           /* files not kept on the stick            */
    INSTALL_NOT_ROOT,           /* "install: only root ..."               */
    INSTALL_REFUSED,            /* "install: FILE is refused: WHY"        */
    INSTALL_FAILED,             /* anything else                          */
};
/* `detail` (may be 0 bytes): the installer's own reason when it gave one
 * (REFUSED: the WHY; FAILED: its message). */
enum install_result install_verdict(const char *text, size_t length, const char *name,
                                    char *detail, size_t detail_size);
const char *install_result_text(enum install_result r);
/* What installing replaces, in words: nothing (a new app), the same
 * version again, or the version installed now. */
void install_replaces_text(const char *old_version, const char *new_version, char *out,
                           size_t size);

/* `settings --install-app FILE` (page_install.c): the install window -
 * the package's name, version, title, description and size, what it
 * replaces, root's password (unless root), then the progress and the
 * result. With --no-window: the same command, path file, hidden shell
 * and reading of its answer, printing the window's message (root only,
 * for the kernel tests). Exit 0 installed, 1 not, 2 usage, 3 not root,
 * 4 no apps here, 5 the package refused. */
int install_app_main(int argc, char **argv);

/* `settings --uninstall-app NAME [--delete-data]` (page_apps.c): what
 * the Apps page's Uninstall does - the same command, the same hidden
 * shell, the same reading of its answer - without a window, for the
 * kernel tests (src/proc/kapp_test.c). Root only: it never asks for a
 * password. Prints the page's message; exit 0 removed, 1 not, 2 usage,
 * 3 not root, 4 no apps here, 7 no such app. */
int apps_uninstall_cli(int argc, char **argv);
/* `settings --create-account NAME` (its password one line on standard
 * input) and `settings --delete-account NAME [--delete-home]`
 * (page_users.c): what the Users page does as root, without a window -
 * what the root dialog runs (TK5c; abi/syscall.h LOGIN_ROOT_RUN). Root
 * only. Prints the shell's answer; exit 0 done, 1 not, 2 usage, 3 not
 * root. */
int users_account_cli(int argc, char **argv);

/* The third-party licences the stick carries (About, "Third-party
 * licences"): /res/licenses/INDEX.txt, written by tools/make_licenses.sh -
 * "key: value" lines, a blank line between entries, "#" lines a comment. */
#define LICENCE_INDEX_PATH "/res/licenses/INDEX.txt"
#define LICENCE_MAX        24
struct licence_entry {
    char name[40];
    char version[64];
    char licence[64];
    char text[96];                  /* the path of its licence text        */
};
/* The entries of the index text, into out[0..max); returns how many. An
 * entry without a name or a text is left out; a value too long is cut;
 * other keys ("used in", "source") are skipped. */
int licence_index_parse(const char *text, size_t length, struct licence_entry *out, int max);

/* ---- your own randomness (page_security.c) ---- */

/*
 * "Add my randomness": the person moves the mouse and types in a training
 * area; the kernel judges every event (lib/entropy_health.h) and credits
 * the irregular ones, at most 4 bits a second from the keyboard and 8
 * from the mouse; the page shows what the input EARNED since the start
 * (HWINFO_RANDOM, read again ~10 times a second) and, at the goal or at
 * Done, asks the kernel to fold it into a new key (SECURITY_RANDOM_FOLD).
 * These are its pure parts; randomness_draw paints the section from a
 * view of plain numbers, so the self-test can check its picture.
 */
#define RANDOMNESS_GOAL_BITS   256
#define RANDOMNESS_TRAIL_MAX   96
enum randomness_stage {
    RANDOMNESS_IDLE,            /* the button                              */
    RANDOMNESS_TRAINING,        /* the area, the bar, the health           */
    RANDOMNESS_FOLDING,         /* asked; the kernel said "a second"       */
    RANDOMNESS_DONE,            /* "A new key was made from your input"    */
    RANDOMNESS_CANCELLED,       /* stopped: nothing lost                   */
    RANDOMNESS_FAILED,          /* the fold was refused (error in view)    */
};
struct randomness_view {
    bool     known;             /* the kernel answered HWINFO_RANDOM       */
    bool     ready, cpu_counted, cpu_untrusted, seed_trusted;
    uint32_t jitter_bits;       /* credited from the boot's timing jitter  */
    uint32_t cpu_source;        /* HWINFO_RANDOM_CPU_*                     */
    uint32_t seed_state;        /* HWINFO_RANDOM_SEED_*                    */
    uint32_t input_bits;        /* earned by input since startup (all of it,
                                 * folded into a key or not yet)           */
    enum randomness_stage stage;
    uint32_t earned_bits;       /* since "Add my randomness"               */
    uint32_t goal_bits;
    uint32_t seconds_left;      /* at the caps, at best                    */
    struct {
        uint32_t earned_bits, cap;
        bool     healthy;
    } source[2];                /* 0 keyboard, 1 mouse                     */
    int      error;             /* RANDOMNESS_FAILED: the kernel's         */
    int      trail_count;       /* the pointer's last places, oldest first,
                                 * relative to the area's corner           */
    int16_t  trail[RANDOMNESS_TRAIL_MAX][2];
};
/* The credit `now` shows earned since `start` (both HWINFO_RANDOM), in
 * whole bits over every source; per source too (source < 0: all). A
 * counter that went back (another start's answer) counts as nothing. */
uint32_t randomness_earned_bits(const struct hwinfo_random *start, const struct hwinfo_random *now,
                                int source);
/* At best how many more seconds to `goal` at the sources' caps: the rest
 * divided by the caps' sum, rounded up (0 when there). */
uint32_t randomness_seconds_left(uint32_t earned, uint32_t goal, uint32_t caps_per_s);
/* The saved seed's state (HWINFO_RANDOM_SEED_*), in words. */
const char *randomness_seed_text(uint32_t state);
/* Where READY came from, in words ("Ready: the processor's generator
 * (RDSEED) seeded it at startup"), from an answer. */
void randomness_status_text(const struct hwinfo_random *r, char *out, size_t size);
/* Draw the section ("Your own randomness") at x, y in a column w wide;
 * returns the y below it. Adds its controls and anchors; *area (may be
 * NULL) gets the training area, when there is one (else w = 0). */
int32_t randomness_draw(struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                        const struct randomness_view *v, struct gfx_rect *area);

/* selftest.c: 0 if every check passed. */
int selftest_run(void);

/* ------------------------------------------------------------- shell.c -- */

/*
 * Run ONE shell command in a hidden terminal (SYS_TERMINAL_OPEN, the
 * same kind of shell the Terminal window has, running as you) and answer
 * its password questions: "Current password: " with `current`, "root's
 * password: " with `admin`, "New password: " and "The same again: " with
 * `fresh` (each may be NULL if not expected; an unexpected question
 * cancels). When the prompt comes back, `done` is called with the
 * shell's last line ("The password of alice was changed."); during the
 * call shell_output() is everything it printed. Passwords are copied and
 * wiped as soon as they are typed in or the job ends.
 * Returns 0, -EBUSY (one at a time) or the error opening the terminal.
 */
/* ---------------------------------------------------------- rootwork.c -- */

/* Root work through the system's root dialog (TK5c): WM_ROOT_* with the
 * file or name; `option` deletes the data or home too. The answer comes
 * to `done`: 0 done, -ECANCELED, -EIO (the dialog said why), or the
 * desktop's error. 0 asked, -EBUSY (one at a time), or wm_ask_root's. */
typedef void (*root_done_fn)(int status);
int  root_work_ask(unsigned action, const char *argument, bool option, root_done_fn done);
bool root_work_busy(void);
/* WM_EVENT_CHOSEN (main.c). */
void root_work_answer(const struct wm_choose_info *c);
/* What to tell the person about a status that isn't 0 (NULL for 0). */
const char *root_work_text(int status);

typedef void (*shell_done_fn)(bool finished, const char *answer);
/* The longest command shell_run types, with its NUL (-ENAMETOOLONG past
 * it: half a command is another command). An install with --expect and
 * --sha256 (K487) is about 200 bytes; the terminal takes 1024. */
#define SHELL_COMMAND_MAX 256
int  shell_run(const char *command, const char *current, const char *admin, const char *fresh,
               shell_done_fn done);
bool shell_busy(void);
/* What the shell printed (cleaned), valid only inside `done`. */
const char *shell_output(size_t *length);
/* The terminal's handle, to wait on it with the window's events (-1). */
int  shell_handle(void);
/* Read what the shell printed and react. Call when its handle is ready
 * and now and then (it also enforces the time limit). */
void shell_poll(void);
/* When shell_poll must be called at the latest (UINT64_MAX: idle). */
uint64_t shell_deadline(void);
/* For a long job (installing an app): instead of the usual time limit,
 * give up only after `idle_ms` without a word from the shell. Call right
 * after shell_run. */
void shell_patience(uint64_t idle_ms);
/* What the shell has printed so far (cleaned), while the job runs: for
 * a job whose output is no secret (the installer's progress lines). */
const char *shell_text_so_far(size_t *length);

/* ----------------------------------------------------------- widgets.c -- */

/* The palette: the desktop's dark Pantheon look, shared with the other
 * apps (look/look.h). */
#define COLOR_SIDEBAR       LOOK_SIDEBAR
#define COLOR_CONTENT       LOOK_WINDOW
#define COLOR_CARD          LOOK_CARD
#define COLOR_CARD_BORDER   LOOK_CARD_BORDER
#define COLOR_SEPARATOR     LOOK_SEPARATOR
#define COLOR_TEXT          LOOK_TEXT
#define COLOR_TEXT_2        LOOK_TEXT_2
#define COLOR_TEXT_3        LOOK_TEXT_3
#define COLOR_DISABLED      LOOK_DISABLED
#define COLOR_HOVER         LOOK_HOVER
#define COLOR_PRESSED       LOOK_PRESSED
#define COLOR_ACCENT        LOOK_ACCENT
#define COLOR_ACCENT_HOVER  LOOK_ACCENT_HOVER
#define COLOR_FIELD         LOOK_FIELD
#define COLOR_FIELD_BORDER  LOOK_FIELD_BORDER
#define COLOR_GOOD          LOOK_GOOD
#define COLOR_WARNING       LOOK_WARNING
#define COLOR_DANGER        LOOK_DANGER

/* Spacing, the same on every page: between a card and what follows it,
 * between sections, and the inner padding of a card. */
#define GAP_AFTER_CARD    12
#define GAP_SECTION       24
#define CARD_PAD          14

struct fonts {
    const struct gfx_font *small;   /* 11 */
    const struct gfx_font *normal;  /* 13 */
    const struct gfx_font *bold;    /* 13 semibold */
    const struct gfx_font *medium;  /* 16 semibold */
    const struct gfx_font *title;   /* 20 semibold */
    const struct gfx_font *large;   /* 28 semibold */
    const struct gfx_font *light;   /* 28 regular: the clock */
};
extern struct fonts fonts;
void fonts_init(void);

/* What a control is, for the keyboard: Enter/Space presses a BUTTON,
 * CHOICE or SWITCH; Left/Right move between the CHOICEs of one id; a
 * FIELD takes typing. A SLIDER is dragged: while the button is held its
 * page's slide() hears the value under the pointer (the page's key()
 * handles Left/Right for it). */
enum control_kind { CONTROL_BUTTON, CONTROL_CHOICE, CONTROL_SWITCH, CONTROL_FIELD,
                    CONTROL_SLIDER };

struct control {
    struct gfx_rect rect;           /* window coordinates, visible part    */
    struct gfx_rect full;           /* all of it (maybe scrolled away)     */
    int             id;             /* the page's own numbering            */
    int             value;          /* which choice (0 for most)           */
    uint8_t         kind;           /* enum control_kind                   */
    bool            enabled;
    struct look_edit *field;        /* a FIELD's text (a click places the
                                     * caret in it), else NULL             */
};
#define MAX_CONTROLS 128

/* The list, and where the pointer and the keyboard are on it (main.c
 * fills `clip`, clears `count` before each draw and reads the rest). */
struct control_state {
    struct control  list[MAX_CONTROLS];
    int             count;
    struct gfx_rect clip;           /* controls are only clickable here    */
    int             hover_id, hover_value;      /* -1: none                */
    int             press_id, press_value;      /* the button held down    */
    int             focus_id, focus_value;      /* -1: none                */
    bool            focus_visible;  /* drawn only after Tab (as macOS)     */
};
extern struct control_state controls;

/* Add a control to this frame's list (clipped to the visible body). */
void control_add(struct gfx_rect r, int id, int value, enum control_kind kind, bool enabled);
/* Is (id, value) under the pointer / being pressed / keyboard-focused? */
bool control_hovered(int id, int value);
bool control_pressed(int id, int value);
bool control_focused(int id, int value);
/* Focus a control (e.g. the first field of a sheet that just opened). */
void control_focus(int id, int value);

/* The anchors of this frame (see ANCHORS above): name -> rectangle. The
 * name is copied (cut to SEARCH_TEXT_MAX), so it may be any text. */
#define MAX_ANCHORS 96
struct anchor {
    char            name[SEARCH_TEXT_MAX];
    struct gfx_rect rect;           /* window coordinates (may be scrolled away) */
};
struct anchor_state {
    struct anchor list[MAX_ANCHORS];
    int           count;
};
extern struct anchor_state anchors;
void anchor_add(const char *name, struct gfx_rect r);
/* The anchor called `name` (ignoring case), or NULL. */
const struct anchor *anchor_find(const char *name);

/* A grouped card (a rounded box) and a separator line inside one. */
void draw_card(struct gfx_surface *s, struct gfx_rect r);
void draw_separator(struct gfx_surface *s, int32_t x, int32_t y, int32_t w);
/* A section heading above a card ("Desktop layout"); also an anchor.
 * Returns the y below. */
int32_t draw_heading(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, const char *text);
/* Grey explanatory text, wrapped; returns the y below it. */
int32_t draw_note(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, const char *text);

/* One row of a card: a label on the left (and a grey detail under it if
 * not NULL), `value` right-aligned (may be NULL). Rows are ROW_H tall.
 * The label is also an anchor. */
#define ROW_H 44
void draw_row(struct gfx_surface *s, struct gfx_rect r, const char *label, const char *detail,
              const char *value);
/* A card of `count` plain label/value rows with separators; returns the
 * y below it (and the gap after a card). */
int32_t draw_table(struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                   const char *const *labels, const char *const *values, int count);

/* The controls. Each draws itself AND joins the control list. */
void ui_switch(struct gfx_surface *s, int32_t right, int32_t cy, int id, bool on, bool enabled);
/* A segmented control of `count` labels; `selected` is lit. Returns its
 * rectangle (x is where it starts: right-aligned at `right`). */
struct gfx_rect ui_segmented(struct gfx_surface *s, int32_t right, int32_t cy, int id,
                             const char *const *labels, int count, int selected, bool enabled);
int32_t segmented_width(const char *const *labels, int count);
enum button_style { BUTTON_NORMAL, BUTTON_PRIMARY, BUTTON_DANGER };
void ui_button(struct gfx_surface *s, struct gfx_rect r, int id, int value, const char *label,
               enum button_style style, bool enabled);
/* Width a button needs for its label. */
int32_t button_width(const char *label);

/* A text field: the shared one-line editing (look/edit.h) on a buffer
 * of FIELD_MAX bytes - LOOK_EDIT_ON(buffer) in a static initializer, or
 * look_edit_init after a memset. It takes printable ASCII only (the text
 * goes to the shell: account names, passwords); a password's field has
 * LOOK_EDIT_SECRET (field_secret): dots, and it is never copied out. A
 * click places the caret, a drag selects (main.c). */
#define FIELD_MAX 72                    /* a Wi-Fi key: 64 hex digits */
void ui_field(struct gfx_surface *s, struct gfx_rect r, int id, struct look_edit *f,
              const char *placeholder, bool enabled);
/* A key for a focused field: true if used. The field's own keys are used
 * even when they change nothing (Backspace when it is empty, Left at the
 * start), so they never reach the page around it. */
bool field_key(struct look_edit *f, const struct input_event *e);
void field_clear(struct look_edit *f);      /* also wipes the old text  */
void field_set(struct look_edit *f, const char *text);
void field_secret(struct look_edit *f, bool secret);

/* A slider across r (give it ~28 px of height: all of r takes clicks),
 * at `permille` (0-1000). Dragging it calls the page's slide(). */
void ui_slider(struct gfx_surface *s, struct gfx_rect r, int id, uint32_t permille,
               bool enabled);

/* A horizontal usage bar (0-1000), green / orange / red as it fills. */
void draw_usage_bar(struct gfx_surface *s, struct gfx_rect r, uint32_t permille);

/* A focus ring around r (keyboard focus). */
void draw_focus_ring(struct gfx_surface *s, struct gfx_rect r, int32_t radius);

/* A spinner (something is being done) of radius r at (cx, cy): eight
 * dots, the bright one going round. It moves only while the page keeps
 * asking to be drawn again (app_animate). */
void draw_spinner(struct gfx_surface *s, float cx, float cy, float r);
/* A small status dot: green for good news, orange for a warning, grey. */
void draw_status_dot(struct gfx_surface *s, float cx, float cy, uint32_t color);

/* The sidebar's category icons: a coloured rounded square with a white
 * symbol, size x size at (x, y). */
enum icon_kind {
    ICON_APPEARANCE, ICON_WALLPAPER, ICON_DISPLAY, ICON_NOTIFICATIONS, ICON_NETWORK,
    ICON_SOUND, ICON_KEYBOARD, ICON_MOUSE, ICON_USERS, ICON_LOCK, ICON_DATETIME,
    ICON_STORAGE, ICON_ABOUT, ICON_SECURITY, ICON_WIFI, ICON_POWER, ICON_APPS,
    ICON_ACCESSIBILITY, ICON_REGION, ICON_AGENTS,
};
void draw_category_icon(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                        enum icon_kind kind);
/* A small check mark in a circle (selected radio cards, success). */
void draw_check_badge(struct gfx_surface *s, float cx, float cy, float r);
/* A round avatar with a person, for accounts (accent: the current one). */
void draw_avatar(struct gfx_surface *s, float cx, float cy, float r, const char *name,
                 bool highlighted);
/* The magnifier of search fields. */
void draw_magnifier(struct gfx_surface *s, float cx, float cy, uint32_t color);

/* A page's "hero" card: a big icon, a title and a line under it, with a
 * coloured status dot before the line (color 0: none). Returns the y
 * below the card. Used by Network, Sound and the others that open with
 * one big fact. */
int32_t draw_hero(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, enum icon_kind icon,
                  const char *title, const char *line, uint32_t dot);

/* ------------------------------------------------------------ the app -- */

/*
 * A category. `draw` paints the page's body into the panel's scrolling
 * area: `area` is the full column it may use (its y already includes the
 * scroll offset), and it returns the height it used. `sheet_open` and
 * `draw_sheet` are for a modal box over the page (Users' "Change
 * password"); while one is open only its controls exist.
 */
struct page {
    const char    *name;
    const char    *key;             /* "sound": `settings sound`, view.page */
    const char    *keywords;        /* for the search (see search_page)    */
    enum icon_kind icon;
    bool           group_end;       /* a gap after it in the sidebar       */
    void    (*enter)(void);         /* shown: refresh what it shows        */
    int32_t (*draw)(struct gfx_surface *s, struct gfx_rect area);
    void    (*activate)(int id, int value);
    bool    (*key_press)(const struct input_event *e);  /* may be NULL     */
    /* Once a second while shown: true = something changed, draw again.
     * May be NULL. */
    bool    (*tick)(void);
    /* Background work, shown or not (may be NULL): do ONE short step if
     * there is something to do, and return the uptime (ms) at which to
     * be called again - UINT64_MAX when there is nothing to do. */
    uint64_t (*work)(uint64_t now);
    bool    (*sheet_open)(void);                        /* may be NULL     */
    void    (*draw_sheet)(struct gfx_surface *s, struct gfx_rect panel);
    void    (*close_sheet)(void);                       /* Esc             */
    /* A slider of the page is being dragged to `permille` (0-1000);
     * `done`: the button was let go. May be NULL (no sliders). */
    void    (*slide)(int id, uint32_t permille, bool done);
    /* The pointer moved (window coordinates), while no sheet is open:
     * for a page that draws where it goes (Security's training area).
     * May be NULL. */
    void    (*pointer)(int32_t x, int32_t y);
};

extern const struct page page_appearance, page_wallpaper, page_display, page_notifications,
                         page_network, page_wifi, page_sound, page_keyboard, page_mouse, page_users,
                         page_lock, page_security, page_power, page_datetime, page_storage,
                         page_apps, page_about, page_accessibility, page_region,
                         page_agents;

/* The app's shared state (main.c). */
struct app_state {
    struct wm_window *window;
    struct settings  *desktop;      /* domain "desktop": what we change     */
    struct settings  *own;          /* domain "settings": page, window size */
    struct settings  *system;       /* domain "system": the system-wide
                                       choices (system_prefs.h, K481)       */
    int32_t screen_w, screen_h, work_h;
};
extern struct app_state app;

/* Something on the page changed: draw it again. */
void app_redraw(void);
/* Draw the page again in a moment (a spinner turning): the event loop
 * wakes up for it, about 12 times a second, while this keeps being
 * asked for. */
void app_animate(void);
/* A page started background work: call every page's work() at once. */
void app_work_soon(void);
/* Show a short line of feedback at the bottom of the page panel. */
void app_toast(bool error, const char *format, ...) PRINTF_FORMAT(2, 3);
/* Save the "desktop" settings now (the desktop sees it within 2 s);
 * reports a failure as a toast. True if saved. */
bool app_save_desktop(void);
/* The system-wide choices (system_prefs.h): read them, and write and
 * save them (the desktop tells every window within 2 s); a failure is
 * a toast, and false. */
void app_system_prefs(struct system_prefs *p);
bool app_save_system(const struct system_prefs *p);
/* Show another page (by its key, "wifi"). */
void app_show_page(const char *key);
/* Start another program (e.g. "disks") in a window of its own. Reports
 * a failure as a toast; true if started. */
bool app_launch(const char *program);
/* The same with one argument (Notepad and a file to open). */
bool app_launch_with(const char *program, const char *argument);

/* Helpers shared by the pages: a centred sheet (modal box) of w x h in
 * the panel, drawn over a dimmed page. Returns the box. */
struct gfx_rect draw_sheet_box(struct gfx_surface *s, struct gfx_rect panel, int32_t w,
                               int32_t h, const char *title);

#endif

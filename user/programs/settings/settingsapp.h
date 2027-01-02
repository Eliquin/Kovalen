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
 *   main.c         the window (a kui app: view and update): sidebar,
 *                  search, the page panel, the once-a-second tick, the
 *                  background work, remembering the page and window size
 *                  (domain "settings")
 *   parts.c        the page's building blocks on kui: headings, cards,
 *                  rows, switches, choices, sliders, actions - and the
 *                  ANCHORS (below)
 *   widgets.c      fonts, the icons and the avatar
 *   model.c        pure computation, no system calls and no drawing:
 *                  search, calendar maths, sizes and durations, network
 *                  numbers, the connection test's verdict, slider scales,
 *                  reading the shell's answers, wallpaper geometry - so
 *                  `settings --selftest` (selftest.c) can check it
 *   shell.c        a shell of our own, out of sight, for root's installs
 *                  and uninstalls (anyone else asks the root dialog,
 *                  rootwork.c)
 *   page_*.c       one file per category
 *   page_install.c not a category: the install window of its own,
 *                  `settings --install-app FILE.kapp` (Files' Install)
 *
 * PAGES ON KUI (TK7)
 * Pages keep no widget objects. A page's view() describes its controls
 * each time (kui keeps the element tree and redraws only what changed),
 * and each control's message comes back to the page's update() as an id
 * and a choice (PM, PMC). The pointer, the keyboard, Tab and an agent's
 * actions are kui's; a person-only control or page (KUI_PERSON_ONLY)
 * refuses an agent's action in kui, and its update refuses an agent's
 * message again (app_refuse_agent).
 *
 * ANCHORS AND THE SEARCH
 * Describing also leaves ANCHORS: every section heading and every row of
 * a card is listed with its name and its element. The search looks at each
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
void size_words(uint64_t bytes, char *out, size_t size);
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

/* ---- the firewall's rule model and guard (page_firewall.c, K418) ---- */

/* Is `r` one of the "Allowed ports" (G7's kind: allow in, a protocol,
 * anyone's, for good)? The same test as the kernel's NET_FW_RULES list
 * (firewall.c is_v1), so every rule shows exactly once on the page. */
bool fw_rule_is_port(const struct net_fw_rule2 *r);
/* A rule in words: `label` its text as `firewall` writes it, first
 * letter capital ("Block both with 10.0.0.5"), outside text made safe to
 * draw; `detail` what it does, where, how much it was used and when it
 * ends ("Blocks - every network - used 3 times, last 2 minutes ago -
 * ends in 1 hour"). `hide_use`: the kernel hid the use of an app's or
 * agent's rule from this caller - said so, never shown as "never used". */
void fw_rule_words(const struct net_fw_rule2 *r, uint64_t now_ms, bool hide_use, char *label,
                   size_t label_size, char *detail, size_t detail_size);
/* A block of the scan and flood guard in words: "10.0.0.9 probed 20
 * closed ports" / "... sent a flood", and "blocked 4 minutes more - block
 * 2 (each repeat doubles) - 31 packets dropped". */
void fw_guard_words(const struct net_guard_entry *e, char *label, size_t label_size,
                    char *detail, size_t detail_size);
/* "Why?" (NET_FW_EXPLAIN): the question from the page's choices and
 * fields - `direction` 0 in / 1 out, `kind` 0 TCP / 1 UDP / 2 a ping,
 * the port (unused for a ping), the other machine's address and,
 * optionally, the app. 0 with *out ready to ask, or -EINVAL with *why
 * saying what to fix. */
int  fw_explain_question(int direction, int kind, const char *port, const char *address,
                         const char *app, struct net_fw_explain *out, const char **why);

/* ---- the security log (page_security.c) ---- */

/* A log line's title ("KIND - SUBJECT") and detail ("WHEN  DETAIL"), the
 * subject and the detail made safe to show (gfx_text_safe: a program can
 * name itself with characters that turn text around or hide a word, and
 * a line must read as what happened; audit 17, L4). `subject` and
 * `detail` are read up to their sizes or '\0'. */
void security_log_words(const char *kind, const char *subject, size_t subject_size,
                        const char *when, const char *detail, size_t detail_size,
                        char *title, size_t title_size, char *line, size_t line_size);

/* ---- the router's MAC trusted (page_network.c, K920; ARP pins, K807) ---- */

/* The pin that holds for adapter `adapter`'s gateway `gateway` now: the
 * gateway pinned (its address) on the network on that adapter, in force
 * there (NET_ARP_PIN_ACTIVE). NULL if none. `pins[0..count)` as
 * NET_FW_ARP_PINS wrote them (count is clamped to NET_ARP_PINS_MAX). */
const struct net_arp_pin *gateway_pin_find(const struct net_arp_pin *pins, int count,
                                           uint32_t adapter, uint32_t gateway);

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
 * " --delete-data" added if asked (root's: anyone else asks the root
 * dialog, rootwork.c).
 * False (and "") if `name` is not an app's name (appconf_name_ok) - so
 * nothing else can ever be typed into the shell - or it doesn't fit. */
bool uninstall_command(const char *name, bool delete_data, char *out, size_t size);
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
 * ("Deleted /home/..." lines), when it was done; `*data_kept` (may be
 * NULL): how many homes kept some of it ("Skipped /home/...", "Not all
 * of /home/...": a link in the way, a failure; audit 18 H2). */
enum uninstall_result uninstall_verdict(const char *text, size_t length, const char *name,
                                        int *data_deleted, int *data_kept);
/* The result in words, for the sheet. */
const char *uninstall_result_text(enum uninstall_result r);

/* ---- installing an app (page_install.c; debt K228) ---- */

/* The shell command that installs the package whose path is in the file
 * `path_file` (`install --path-file`, so the package's own path never
 * goes into a shell line): "install --path-file F --expect NAME --sha256
 * HEX --progress --yes" (root's, as uninstall_command's). HEX is the
 * SHA-256 of the package as the window read it (K487: the installer
 * refuses other bytes). False (and "") if `path_file` is not absolute or
 * holds anything but A-Z a-z 0-9 / . _ -, or `name` is not an app's
 * name, or `sha256` is not 64 lowercase hex digits, or it doesn't fit. */
bool install_command(const char *path_file, const char *name, const char *sha256,
                     char *out, size_t size);
/* The install window's file in /tmp holding the package's path (random
 * name, private, made new; page_install.c): its name into out[size];
 * 0 or an error. */
int install_path_file_write(const char *package, char *out, size_t size);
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
#define LICENCE_MAX        64       /* 18 today; past it, "N more" shows */
#define LICENCE_INDEX_MAX  (64 * 1024)  /* bytes read of the index          */
struct licence_entry {
    char name[40];
    char version[64];
    char licence[64];
    char text[96];                  /* the path of its licence text        */
};
/* The entries of the index text, into out[0..max); returns how many. An
 * entry without a name or a text is left out; a value too long is cut;
 * other keys ("used in", "source") are skipped. *more (unless NULL): the
 * whole entries past max, so a list too long says so rather than lose
 * its end (crediting every part is the licences' rule; audit 17, L10). */
int licence_index_parse(const char *text, size_t length, struct licence_entry *out, int max,
                        int *more);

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
/* The section ("Your own randomness") as kui elements (page_security.c;
 * declared next to the parts, as it needs kui_ui). */

/* A USB device in words, for Devices: what it is ("Keyboard", "Storage",
 * "Hub", ...) from its kinds (HWINFO_USB_*) and class, and its speed
 * ("High speed, 480 Mbit/s") from the xHCI speed id. Never NULL. */
const char *usb_kind_text(uint32_t kinds, uint8_t device_class);
const char *usb_speed_text(uint8_t speed);

/* selftest.c: 0 if every check passed. */
int selftest_run(void);
/* The pictures Settings keeps across its move to kui (main.c draws them
 * headless; selftest.c hashes them). */
enum { SETTINGS_SCENE_APPEARANCE, SETTINGS_SCENE_ACCESSIBILITY, SETTINGS_SCENE_REGION,
       SETTINGS_SCENE_NOTIFICATIONS, SETTINGS_SCENE_SHORT, SETTINGS_SCENE_SEARCH,
       SETTINGS_SCENE_PANEL, SETTINGS_SCENE_ACCESSIBILITY_CONTRAST,
       SETTINGS_SCENE_PANEL_CONTRAST, SETTINGS_SCENE_PANEL_LIGHT, SETTINGS_SCENE_DEFAULTS,
       SETTINGS_SCENE_DESKTOP_ICONS, SETTINGS_SCENE_DESKTOP_ICONS_LIGHT,
       SETTINGS_SCENE_DESKTOP_ICONS_CONTRAST,      /* K1023 */
       SETTINGS_SCENE_LAUNCHER, SETTINGS_SCENE_LAUNCHER_LIGHT, SETTINGS_SCENE_LAUNCHER_CONTRAST,
       SETTINGS_SCENE_COUNT };
int settings_scene(int which, struct gfx_surface *out);
/* page_panel.c, for the self-test (K1030-K1033): send the launcher
 * section's control `what` ("tool", "columns", "column", "row", "margin",
 * "reset") the message a person's (or another source's) change would,
 * with `choice` (a tool's id) and `value`. -EINVAL for an unknown name. */
int panel_launcher_test_send(const char *what, int choice, int64_t value, uint32_t source);
/* main.c, for the self-tests: the window without a screen, on `page`,
 * w x h pixels (0, or an error; *out is the app to end in any case if
 * not NULL); time passing; the end. */
struct kui_app;
int  settings_headless_start(const char *page, int32_t w, int32_t h, struct kui_app **out);
int  settings_headless_settle(struct kui_app *a, int32_t w, int32_t h, uint32_t ms);
void settings_headless_end(struct kui_app *a);
void settings_headless_visible(struct kui_app *a, bool shown);   /* audit 17, M4 */
bool settings_headless_ticking(void);
/* main.c, for the self-test: where the element at keys[0..count) of
 * category c's sidebar entry was drawn (the tree; false if not shown). */
bool settings_sidebar_rect(struct kui_app *a, int c, const char *const *keys, int count,
                           struct gfx_rect *out);

/* ------------------------------------------------------------- shell.c -- */

/*
 * Run ONE shell command in a hidden terminal (SYS_TERMINAL_OPEN: kosh,
 * the shell the Terminal window has, as a program of ours) and answer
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
/* The dialog's answer to request `request` (main.c). */
void root_work_answer(uint32_t request, int status);
/* main.c: ask through kui (kui_ask_root); the request or an error. */
int  app_ask_root(unsigned action, const char *argument, bool option);
/* What to tell the person about a status that isn't 0 (NULL for 0). */
const char *root_work_text(int status);

typedef void (*shell_done_fn)(bool finished, const char *answer);
/* The longest command shell_run types, with its NUL (-ENAMETOOLONG past
 * it: half a command is another command). An install with --expect and
 * --sha256 (K487) is about 200 bytes; the terminal takes 1024. */
#define SHELL_COMMAND_MAX 256
/* Root's hidden shell runs `command` (audit 17: no password is ever
 * typed; a job the shell asks one of ends, nothing changed). */
int  shell_run(const char *command, shell_done_fn done);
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

/* The sidebar's category icons: a coloured rounded square with a white
 * symbol, size x size at (x, y). */
enum icon_kind {
    ICON_APPEARANCE, ICON_WALLPAPER, ICON_DISPLAY, ICON_NOTIFICATIONS, ICON_NETWORK,
    ICON_SOUND, ICON_KEYBOARD, ICON_MOUSE, ICON_USERS, ICON_LOCK, ICON_DATETIME,
    ICON_STORAGE, ICON_ABOUT, ICON_SECURITY, ICON_WIFI, ICON_POWER, ICON_APPS,
    ICON_ACCESSIBILITY, ICON_REGION, ICON_AGENTS, ICON_ETHERNET, ICON_DEVICES,
    ICON_STARTUP, ICON_SOFTWARE, ICON_HARDWARE, ICON_FIREWALL, ICON_CAMERA,
    ICON_CLIPBOARD, ICON_TRASH,
    ICON_COUNT
};
void draw_category_icon(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                        enum icon_kind kind);
/* A round avatar with a person, for accounts (accent: the current one). */
void draw_avatar(struct gfx_surface *s, float cx, float cy, float r, const char *name,
                 bool highlighted);

/* -------------------------------------------------------------- parts.c -- */

/*
 * THE PAGES ON KUI (TK7). A page is described, not drawn: its view()
 * adds kui elements for what is true now (the declarative toolkit,
 * docs/TOOLKIT.md), and the toolkit draws them, moves the keyboard,
 * scrolls, and lists every control in the meaning tree, so a screen
 * reader or an agent finds "Reduce motion" by name.
 *
 * MESSAGES. A control of a page sends page_msg(id, choice): main.c's
 * update hands it back to that page's update() with the page's own id
 * and choice (a segmented control's part, a list's button). The
 * message also says who acted (m->source: the person, an agent, the
 * program) and the new value or text.
 *
 * THE PARTS. Settings' look - headings, cards of rows with a label, a
 * grey line under it and a control at the right, notes, the hero card
 * that opens a page - is the part_* functions below, so every page looks
 * the same and a change of look is made once. Each row and heading is
 * named after its label: the search's ANCHORS. A search result opens its
 * page, scrolls to the row of that name and lights it for a moment.
 * Containers that hold anchored rows are opened with part_* (they are
 * keyed, so the row's id is known before the frame is laid out).
 */
#include "kui/kui.h"

#define PAGE_MSG_BASE 0x01000000u       /* page messages: base | page<<16 |
                                           id<<8 | choice                  */
#define PAGE_ID_MAX   255
#define PAGE_CHOICE_MAX 255
/* The message of control `id` (1-255) of the page being described, with
 * `choice` (0-255). */
uint32_t page_msg(int id, int choice);
#define PM(id)       page_msg((id), 0)
#define PMC(id, c)   page_msg((id), (c))

enum part_style { PART_NORMAL, PART_PRIMARY, PART_DANGER };
enum part_dot { DOT_NONE, DOT_GOOD, DOT_WARNING, DOT_DANGER, DOT_GREY };

/* Called by main.c around a page's view: `column` is the id of the
 * page's keyed column; `flash` the anchor to light ("" none). */
void parts_begin(kui_ui *ui, kui_id column, const char *flash);
void parts_end(void);
/* The id of the row or heading called `name` (ignoring case) in the
 * frame just described, or 0. */
kui_id parts_anchor(const char *name);
/* The control at its right (the row's "ctl"), for the keyboard. */
kui_id parts_anchor_control(const char *name);

/* A section heading above a card ("Colours"). */
void part_heading(kui_ui *ui, const char *text);
/* A card of rows (close with part_close); `key` distinguishes cards of
 * a page without a heading of their own (NULL: numbered). */
void part_card_open(kui_ui *ui, const char *key);
/* The same with element flags on the card: KUI_PERSON_ONLY keeps agents
 * off everything in it (TK9: the High contrast switch). */
void part_card_open_flags(kui_ui *ui, const char *key, uint32_t flags);
/* A row: the label (an anchor) and `detail` in grey under it, at the
 * left; what the caller adds next goes at the right (give the control
 * KUI_KEY("ctl")). Close with part_close. */
void part_row_open(kui_ui *ui, const char *label, const char *detail);
/* The same with a 16-point picture before the words (an app's icon,
 * app_catalog.h); `version` changes when its pixels do. */
void part_row_open_picture(kui_ui *ui, const char *label, const char *detail,
                           const struct gfx_surface *picture, uint64_t version);
/* The same with a 20-point drawn picture (K1030: the launcher's own
 * toolbar icons, in the theme's text colour). */
void part_row_open_painted(kui_ui *ui, const char *label, const char *detail,
                           const struct kui_painter *painter);
/* For the selftest (K681): Settings > Sound shows these programs and a
 * sound device, not the computer's (NULL: the computer's again). */
void sound_test_programs(const struct audio_program *list, size_t count);
/* The selftest's Wi-Fi (K778): the page shows this status, scan list and
 * saved networks instead of the kernel's; NULL status: the kernel's again. */
void wifi_test_feed(const struct net_wifi_status *status, const struct net_wifi_bss *list,
                    int count, const struct net_wifi_known *saved, int saved_count);
void part_close(kui_ui *ui);
/* A line between two rows of a card. */
void part_line(kui_ui *ui);
/* Whole rows. */
void part_value(kui_ui *ui, const char *label, const char *detail, const char *value);
void part_switch(kui_ui *ui, const char *label, const char *detail, int id, bool on,
                 bool enabled);
void part_choices(kui_ui *ui, const char *label, const char *detail, int id,
                  const char *const *labels, int count, int chosen, bool enabled);
void part_slider(kui_ui *ui, const char *label, const char *detail, int id, int32_t value,
                 int32_t min, int32_t max, int32_t step, bool enabled);
/* A row whose right side is one button. */
void part_action(kui_ui *ui, const char *label, const char *detail, const char *button,
                 int id, int choice, enum part_style style, bool enabled);
/* A card of plain label/value rows. */
void part_table(kui_ui *ui, const char *key, const char *const *labels,
                const char *const *values, int count);
/* Grey explanatory text, wrapped. */
void part_note(kui_ui *ui, const char *text);
/* A line of text in a status colour (an error under a field). */
void part_status(kui_ui *ui, const char *text, enum part_dot dot);
/* A button (no row). */
void part_button(kui_ui *ui, const char *label, int id, int choice, enum part_style style,
                 bool enabled);
/* The card that opens a page: a big icon, a title, a line under it with
 * a status dot. */
void part_hero(kui_ui *ui, enum icon_kind icon, const char *title, const char *line,
               enum part_dot dot);
/* A text control's message: its text into out (NUL-ended, cut to fit;
 * false if it was cut). The text is only valid during update. */
bool part_text(const struct kui_msg *m, char *out, size_t size);
/* The key for a container of the page's own making that a search should
 * find as `name` (an anchor): give it as the container's .key. */
uint64_t part_anchor_key(const char *name);
/* A category icon of `points` as an image element (drawn once per size). */
void part_icon(kui_ui *ui, enum icon_kind icon, int32_t points);
/* A status dot as a small element. */
void part_dot(kui_ui *ui, enum part_dot dot);
/* A row of buttons at the right (a card's or a dialog's): open, add
 * part_button()s, part_close. */
void part_buttons_open(kui_ui *ui);
/* page_security.c: the "Your own randomness" section from a view of
 * plain numbers (so the self-test can check its picture); its training
 * area sends `area_id` (pointer moves, raw keys). */
struct randomness_view;
void randomness_view_section(kui_ui *ui, const struct randomness_view *v, int area_id);
/* page_firewall.c (K418): the firewall's other rules, the scan guard's
 * blocks and "Why?" from plain values, so the self-test can hash the
 * picture. Pointers are the caller's for the call. */
enum { FW_EXPLAIN_NONE, FW_EXPLAIN_ALLOWED, FW_EXPLAIN_BLOCKED, FW_EXPLAIN_ERROR };
struct fw_model_view {
    bool root;                          /* the switches and buttons work    */
    bool strict;                        /* NET_FW_STRICT                    */
    bool redacted;                      /* the kernel hid an app rule's use */
    const struct net_fw_rule2 *rules;   /* not the allowed ports            */
    int  rule_count, rule_more;         /* shown; not shown                 */
    uint64_t now_ms;                    /* uptime the rules were read       */
    const struct net_guard_entry *guard;
    int  guard_count, guard_more;
    int  ex_direction, ex_kind;         /* "Why?": the choices              */
    const char *ex_port, *ex_address, *ex_app;
    int  ex_state;                      /* FW_EXPLAIN_*                     */
    const char *ex_text;                /* the answer (or what to fix)      */
};
void firewall_model_section(kui_ui *ui, const struct fw_model_view *v);
/* page_network.c (K920): the router's MAC trusted, per adapter with a
 * network, from plain values (the self-test hashes the picture). */
struct gateway_trust {
    char     ifname[8];
    uint32_t gateway;                   /* its IPv4 address (0: none yet)   */
    bool     mac_known;                 /* the router's MAC is learned      */
    uint8_t  mac[6];                    /* root: the MAC (else zeros)       */
    bool     mac_hidden;                /* not root: the kernel hides MACs  */
    bool     pinned;                    /* a pin holds here now             */
    uint8_t  pinned_mac[6];             /* root: the pinned MAC             */
    uint64_t refused;                   /* claims by another MAC refused    */
    uint64_t refused_ago_ms;            /* since the last (refused > 0)     */
    bool     claimant_known;            /* root: the last claimant's MAC    */
    uint8_t  claimant[6];
};
struct gateway_view {
    bool root;                          /* may trust and forget             */
    bool can_read;                      /* the pins may be read (-EPERM: no) */
    bool busy;                          /* root's dialog is open            */
    int  count;
    struct gateway_trust a[NET_ADAPTERS_MAX];
};
void gateway_view_section(kui_ui *ui, const struct gateway_view *v);
/* page_ethernet.c: an adapter's table (Ethernet and Wi-Fi show it). */
void part_adapter(kui_ui *ui, const struct net_adapter_info *a);
/* The icons' pictures, freed at exit. */
void parts_free(void);

/* ------------------------------------------------------------ the app -- */

/*
 * A category: one page of the window. The sidebar's tree, the stable
 * keys and the search come from the one table in categories.c. Each
 * function may be NULL except view.
 */
struct page {
    const char    *name;
    const char    *key;             /* stable: "network/wifi" (`settings
                                       network/wifi`, view.page, agents)   */
    const char    *aliases;         /* older keys that still open it:
                                       "wifi|wlan" ('|' between)           */
    const char    *keywords;        /* for the search (see search_page)    */
    enum icon_kind icon;
    void    (*enter)(void);         /* shown: refresh what it shows        */
    /* Describe the page's body (and its dialog, when one is open: a
     * kui_dialog_open layer, which sends its .msg with KUI_WHAT_CLOSE
     * when Esc or a click outside dismisses it). */
    void    (*view)(kui_ui *ui);
    void    (*update)(int id, int choice, const struct kui_msg *m);
    /* Once a second while shown: true = something changed. */
    bool    (*tick)(void);
    /* Background work, shown or not: do ONE short step if there is
     * something to do, and return the uptime (ms) at which to be called
     * again - UINT64_MAX when there is nothing to do. */
    uint64_t (*work)(uint64_t now);
    /* Another page was opened: close any dialog of this one. */
    void    (*leave)(void);
    /* The person's alone (KUI_PERSON_ONLY on the page and its dialogs):
     * agents may read it in the meaning tree but not act on it. For the
     * pages that widen what agents may do or weaken the computer's
     * defences: AI and agents, Firewall, Privacy & Security, Accounts,
     * Sign-in & Lock, Apps, Startup apps, Network and Wi-Fi (TK8a; the
     * page's dialogs carry PAGE_DIALOG_FLAGS, as a layer's parent is the
     * window, not the page). */
    bool     person_only;
};
/* A dialog's flags on a person-only page. */
#define PAGE_DIALOG_FLAGS KUI_PERSON_ONLY

extern const struct page page_appearance, page_wallpaper, page_panel, page_display, page_notifications,
                         page_network, page_wifi, page_ethernet, page_sound, page_devices,
                         page_keyboard, page_mouse, page_users, page_lock, page_security,
                         page_firewall, page_power, page_datetime, page_storage, page_apps,
                         page_startup, page_about, page_software, page_hardware,
                         page_accessibility, page_region, page_agents,
                         page_microphone, page_camera, page_defaults, page_trash,
                         page_clipboard;
extern const struct page page_desktop_icons;   /* K1023 */

/* categories.c: the sidebar's tree, in order. */
struct category {
    const struct page *page;
    int                parent;          /* index of its parent, or -1       */
};
extern const struct category categories[];
extern const int category_count;
/* The category whose key or one of whose aliases is `key` (ignoring
 * case), or -1. */
int category_find(const char *key);
/* Does category i have sub-pages? */
bool category_has_children(int i);

/* The app's shared state (main.c). */
struct app_state {
    kui_app          *kui;          /* NULL headless before the app exists */
    struct settings  *desktop;      /* domain "desktop": what we change     */
    struct settings  *own;          /* domain "settings": page, window size */
    struct settings  *system;       /* domain "system": the system-wide
                                       choices (system_prefs.h, K481)       */
    int32_t screen_w, screen_h, work_h;
};
extern struct app_state app;

/* Something on the page changed outside an update (kept for clarity:
 * kui describes the view again after every message anyway). */
void app_redraw(void);
/* A page started background work: call every page's work() at once. */
void app_work_soon(void);
/* Show a short line of feedback at the bottom of the window. */
void app_toast(bool error, const char *format, ...) PRINTF_FORMAT(2, 3);
/* Save the "desktop" settings now (the desktop sees it within 2 s);
 * reports a failure as a toast. True if saved. A failed save drops the
 * change (settings_discard), so what shows is what is in the file. */
bool app_save_desktop(void);
/* A control that is the person's alone (KUI_PERSON_ONLY on it, so kui
 * refuses an agent's action first): true, with a toast naming the rule,
 * if an agent's message got here all the same - the update then does
 * nothing. `what`: "Do Not Disturb", "the keyboard layout". */
bool app_refuse_agent(const struct kui_msg *m, const char *what);
/* The system-wide choices (system_prefs.h): read them, and write and
 * save them (the desktop tells every window within 2 s); a failure is
 * a toast, and false. */
void app_system_prefs(struct system_prefs *p);
bool app_save_system(const struct system_prefs *p);
/* Show another page (by its key or an alias). */
void app_show_page(const char *key);
/* Start another program (e.g. "disks") in a window of its own. Reports
 * a failure as a toast; true if started. */
bool app_launch(const char *program);
/* The same with one argument (Notepad and a file to open). Give a full
 * /bin path: a bare name falls back to an installed app of that name.
 * Run as administrator (app_root_task), only the root dialog's
 * allow-list starts; anything else is a toast saying why (K539). */
bool app_launch_with(const char *program, const char *argument);
/* K539: was Settings run as administrator by the root dialog (a root
 * task)? Its pages switch off what would start another program. The
 * self-test sets it with app_test_root_task. */
bool app_root_task(void);
void app_test_root_task(bool on);
/* The toast shown last ("" none), for the self-test. */
const char *app_toast_text(void);
/* Ask the person to choose a file in the system's chooser (TK5a): the
 * answer comes to the page's update as its `id` with KUI_WHAT_CHOSEN.
 * The request (> 0) or an error. */
int app_choose(int id, unsigned mode, const char *start, const char *types);
/* page_firewall.c: the rule examples its note shows (K1044). */
extern const char *const firewall_rule_examples[2];

/* page_trash.c, for the selftest: use this transferk (its published test
 * name; NULL: the desktop's) and this Trash (NULL: the person's); the
 * numbers shown, whether work is going on, and whether the Empty Trash
 * dialog is open. */
void trash_page_use(const char *service, const char *trash);
bool trash_page_state(uint64_t *items, uint64_t *files, uint64_t *bytes, bool *busy);
/* page_clipboard.c, for the selftest: the history items the page shows. */
int clipboard_page_items(void);
/* page_notifications.c, for the selftest: the switches and the record in
 * `folder` (NULL: /config); how many senders the Apps list shows. */
void notifications_page_use(const char *folder);
int notifications_page_senders(void);
/* page_about.c: when this stick was set up to keep files, in words. */
void about_installed_words(char *out, size_t size);
/* About's kernel name, build and machine, read again from SYS_HWINFO
 * (for the self-test; "" where the kernel did not say). */
void about_kernel_facts(char *version, char *built, char *machine_out, size_t size);
/* Is the window being drawn without a screen (a self-test's scene)? */
bool app_headless(void);

#endif

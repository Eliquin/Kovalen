/*
 * notify - show a notification on the desktop.
 *
 *   run notify TITLE [TEXT] [-i ICON]
 *   run notify --live [OPTIONS] TITLE [TEXT]
 *
 * The first form pops up an island for a few seconds, kept in the panel
 * bell's list (WM_NOTIFY). ICON names a picture in /res ("info" for
 * /res/info.bmp - the default). For scripts and programs that have no
 * window of their own:
 *
 *   run notify "Copy finished" "big.iso is on the stick"
 *
 * --live keeps a LIVE island (K1310 step 2; protocol.h "LIVE ISLANDS",
 * docs/NOTIFICATIONS.md 9) for as long as this command runs - a live
 * island belongs to its program and goes when it ends - and is how a
 * script or an agent shows progress or asks with buttons:
 *
 *   --progress N|busy   a progress ring: N per cent (0-100), or busy
 *   --left SECONDS      "· N min left" beside it
 *   --reminder          the reminder kind (a title, a line, buttons)
 *   --ongoing           stays until it is over (not the pop-up time)
 *   --urgent            first in the stack; stays until closed (never
 *                       through Do Not Disturb)
 *   --button LABEL      a button (twice at most)
 *   --id N              which of this run's islands (0-3; 0)
 *   -i ICON             its picture
 *
 * What happens to it is printed, one line each, for the script to read:
 *   button N LABEL      the person pressed button N (0 or 1)
 *   closed              the person closed it with X (it is over)
 *   hidden              an ongoing progress island was put away (X); it
 *                       is still in the bell's list and comes back when
 *                       it is done
 *   ended               its time ran out, or the bell took it (over)
 *   refused WORDS       the desktop refused it, and why
 * Changes are read from standard input when it is a pipe or a file (not
 * typed keys), one per line, and applied to the island named by the last
 * `id` (each is a new SET of it):
 *   progress N|busy     left SECONDS|none    title TEXT    text TEXT
 *   ongoing on|off      done [TEXT]          (ongoing off, 100 %, "Done")
 *   id N                (the next lines change island N; it is made with
 *                        the options given so far when first changed)
 *   clear [N]           take island N (or the current one) away
 * notify ends when its islands are over (closed, ended, or cleared) and
 * the input, if any, has ended; Ctrl+C ends it at once (its islands go
 * with it).
 *
 *   ( for p in 10 40 80; do echo "progress $p"; sleep 1; done; echo done ) \
 *       | run notify --live --ongoing --progress 0 "Backing up"
 *   run notify --live --reminder --button Yes --button No "Proceed?"
 */
#include "kovalen.h"
#include "wm/wm.h"
#include "command.h"
#include "line_feed.h"

#define LINE_MAX_BYTES 256

static void usage(void)
{
    printf("usage: notify TITLE [TEXT] [-i ICON]\n"
           "       notify --live [--progress N|busy] [--left SECONDS] [--reminder] [--ongoing]\n"
           "                     [--urgent] [--button LABEL]... [--id N] [-i ICON] TITLE [TEXT]\n"
           "  --live keeps the island while notify runs: it prints what the person does\n"
           "  (button N LABEL, closed, hidden, ended, refused WORDS) and reads changes, one\n"
           "  per line, from a piped or redirected input: progress N|busy, left\n"
           "  SECONDS|none, title TEXT, text TEXT, ongoing on|off, done [TEXT], id N,\n"
           "  clear [N].\n");
}

/* The island as the options and the changes have made it so far. */
static struct {
    uint8_t  kind, flags;
    uint16_t progress;                  /* per mille or WM_ISLAND_BUSY      */
    uint32_t left;                      /* 0: none                          */
    char     title[WM_ISLAND_TITLE_MAX];
    char     text[WM_ISLAND_BODY_MAX];
    char     icon[WM_ICON_MAX];
    char     buttons[WM_ISLAND_BUTTONS][WM_ISLAND_BUTTON_MAX];
    int      button_count;
    uint32_t id;
    uint32_t live;                      /* bit i: island i is up (ours)     */
} il = { .kind = WM_ISLAND_MESSAGE };

static bool number(const char *text, uint32_t max, uint32_t *out)
{
    if (text == NULL || *text == '\0')
        return false;
    uint64_t v = 0;
    for (const char *p = text; *p != '\0'; p++) {
        if (*p < '0' || *p > '9')
            return false;
        v = v * 10 + (uint64_t)(*p - '0');
        if (v > max)
            return false;
    }
    *out = (uint32_t)v;
    return true;
}

/* Copy, refusing what doesn't fit (the desktop refuses it too). */
static bool set_text(char *field, size_t size, const char *text, const char *what)
{
    if (strlen(text) >= size) {
        printf("notify: the %s is longer than %u bytes\n", what, (unsigned)(size - 1));
        return false;
    }
    strlcpy(field, text, size);
    return true;
}

static bool progress_of(const char *text, uint16_t *out)
{
    uint32_t pct;
    if (strcmp(text, "busy") == 0) {
        *out = WM_ISLAND_BUSY;
        return true;
    }
    if (!number(text, 100, &pct))
        return false;
    *out = (uint16_t)(pct * 10);
    return true;
}

/* Send island il.id as it is now. */
static int send_island(void)
{
    struct wm_island i = {
        .kind = il.kind, .flags = il.flags, .progress = il.progress, .seconds_left = il.left,
        .title = il.title, .body = il.text, .icon = il.icon,
        .buttons = { il.button_count > 0 ? il.buttons[0] : NULL,
                     il.button_count > 1 ? il.buttons[1] : NULL },
    };
    struct wm_island_set m;
    uint32_t rule = 0;
    int err = wm_island_build(il.id, &i, &m, &rule);
    if (err == -EINVAL) {
        printf("refused %s\n", wm_island_rule_text(rule));
        return err;
    }
    if (err == 0)
        err = wm_island_set(il.id, &i);
    if (err < 0) {
        printf("notify: %s\n", err == -ENOENT ? "no desktop to show it on" : error_name(err));
        return err;
    }
    il.live |= 1u << il.id;
    return 0;
}

/* One line of changes. False: a line that isn't understood (said). */
static bool change(char *line)
{
    char *arg = strchr(line, ' ');
    if (arg != NULL)
        *arg++ = '\0';
    else
        arg = "";
    uint32_t n;
    if (strcmp(line, "progress") == 0) {
        if (!progress_of(arg, &il.progress)) {
            printf("notify: progress is 0-100 or busy\n");
            return false;
        }
        il.kind = WM_ISLAND_PROGRESS;
    } else if (strcmp(line, "left") == 0) {
        if (strcmp(arg, "none") == 0)
            il.left = 0;
        else if (!number(arg, WM_ISLAND_SECONDS_MAX, &il.left)) {
            printf("notify: left is 0-%u seconds or none\n", WM_ISLAND_SECONDS_MAX);
            return false;
        }
    } else if (strcmp(line, "title") == 0) {
        if (!set_text(il.title, sizeof il.title, arg, "title"))
            return false;
    } else if (strcmp(line, "text") == 0) {
        if (!set_text(il.text, sizeof il.text, arg, "text"))
            return false;
    } else if (strcmp(line, "ongoing") == 0) {
        if (strcmp(arg, "on") == 0)
            il.flags |= WM_ISLAND_ONGOING;
        else if (strcmp(arg, "off") == 0)
            il.flags &= (uint8_t)~WM_ISLAND_ONGOING;
        else {
            printf("notify: ongoing on or off\n");
            return false;
        }
    } else if (strcmp(line, "done") == 0) {
        il.flags &= (uint8_t)~WM_ISLAND_ONGOING;
        if (il.kind == WM_ISLAND_PROGRESS)
            il.progress = 1000;
        il.left = 0;
        if (!set_text(il.text, sizeof il.text, arg[0] != '\0' ? arg : "Done", "text"))
            return false;
    } else if (strcmp(line, "id") == 0) {
        if (!number(arg, WM_ISLANDS_PER_PROGRAM - 1, &n)) {
            printf("notify: id is 0-%d\n", WM_ISLANDS_PER_PROGRAM - 1);
            return false;
        }
        il.id = n;
        return true;                    /* made at its first change */
    } else if (strcmp(line, "clear") == 0) {
        n = il.id;
        if (arg[0] != '\0' && !number(arg, WM_ISLANDS_PER_PROGRAM - 1, &n)) {
            printf("notify: clear takes an id, 0-%d\n", WM_ISLANDS_PER_PROGRAM - 1);
            return false;
        }
        (void)wm_island_clear(n);
        il.live &= ~(1u << n);
        return true;
    } else {
        printf("notify: \"%s\" is not a change (progress, left, title, text, ongoing, done, "
               "id, clear)\n", line);
        return false;
    }
    return send_island() == 0;
}

/* A line of changes read (line_feed): applied, or a line over the limit
 * refused out loud (never cut and applied in part). */
static void line_done(void *ctx, enum line_feed_what what, const char *line)
{
    int *status = ctx;
    if (what == LINE_FEED_TOO_LONG) {
        printf("notify: a line over %d bytes ignored\n", LINE_MAX_BYTES - 1);
        *status = 1;
        return;
    }
    char copy[LINE_MAX_BYTES];
    strlcpy(copy, line, sizeof copy);
    if (!change(copy))
        *status = 1;
}

/* The --live loop: events out, changes in. */
static int live_loop(void)
{
    /* Handle 0 is the input only when it is redirected; otherwise the
     * number is free, and may be any handle of ours (a port of the
     * window library's): never read then. */
    bool input = command_input_redirected();
    char line[LINE_MAX_BYTES];
    struct line_feed feed;
    line_feed_init(&feed, line, sizeof line);
    int status = 0;
    while (il.live != 0 || input) {
        struct wm_event e;
        uint32_t ready = 0;
        int r = wm_wait_event_or(&e, TIMEOUT_FOREVER, input ? 0 : -1, &ready);
        if (r < 0) {
            printf("notify: the desktop went away\n");
            return 1;
        }
        if (r == 1 && e.type == WM_EVENT_ISLAND) {
            uint32_t bit = 1u << e.island.id;
            switch (e.island.what) {
            case WM_ISLAND_EV_BUTTON:
                printf("button %u %s\n", e.island.button, il.buttons[e.island.button]);
                break;
            case WM_ISLAND_EV_CLOSED:
                printf("closed\n");
                il.live &= ~bit;
                break;
            case WM_ISLAND_EV_HIDDEN:
                printf("hidden\n");
                break;
            case WM_ISLAND_EV_ENDED:
                printf("ended\n");
                il.live &= ~bit;
                break;
            case WM_ISLAND_EV_REFUSED:
                printf("refused %s\n", wm_island_rule_text(e.island.rule));
                il.live &= ~bit;
                status = 1;
                break;
            default:
                break;
            }
            continue;
        }
        if (r == 1 && e.type == WM_EVENT_GONE) {
            printf("notify: the desktop went away\n");
            return 1;
        }
        if (r != 2)
            continue;
        if (ready & HANDLE_READABLE) {
            char chunk[128];
            long got = file_read(0, chunk, sizeof chunk);
            if (got <= 0)
                input = false;          /* the input ended: wait for the islands */
            else
                line_feed_put(&feed, chunk, (size_t)got, line_done, &status);
        } else if (ready & (HANDLE_HUNG_UP | HANDLE_INVALID)) {
            input = false;
        }
        if (!input)
            line_feed_end(&feed, line_done, &status);   /* a last line without '\n' */
    }
    return status;
}

int main(int argc, char **argv)
{
    const char *title = NULL, *text = "", *icon = "info";
    bool live = false, bad = false;
    int plain = 0;
    for (int i = 1; i < argc && !bad; i++) {
        const char *a = argv[i];
        bool has = i + 1 < argc;
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            usage();
            return 0;
        } else if (strcmp(a, "-i") == 0 && has) {
            icon = argv[++i];
        } else if (strcmp(a, "--live") == 0) {
            live = true;
        } else if (strcmp(a, "--progress") == 0 && has) {
            live = true;
            il.kind = WM_ISLAND_PROGRESS;
            if (!progress_of(argv[++i], &il.progress)) {
                printf("notify: --progress is 0-100 or busy\n");
                return 2;
            }
        } else if (strcmp(a, "--left") == 0 && has) {
            live = true;
            if (!number(argv[++i], WM_ISLAND_SECONDS_MAX, &il.left)) {
                printf("notify: --left is 0-%u seconds\n", WM_ISLAND_SECONDS_MAX);
                return 2;
            }
        } else if (strcmp(a, "--reminder") == 0) {
            live = true;
            il.kind = WM_ISLAND_REMINDER;
        } else if (strcmp(a, "--ongoing") == 0) {
            live = true;
            il.flags |= WM_ISLAND_ONGOING;
        } else if (strcmp(a, "--urgent") == 0) {
            live = true;
            il.flags |= WM_ISLAND_URGENT;
        } else if (strcmp(a, "--button") == 0 && has) {
            live = true;
            if (il.button_count == WM_ISLAND_BUTTONS) {
                printf("notify: at most %d buttons\n", WM_ISLAND_BUTTONS);
                return 2;
            }
            if (!set_text(il.buttons[il.button_count], WM_ISLAND_BUTTON_MAX, argv[++i],
                          "button's label"))
                return 2;
            il.button_count++;
        } else if (strcmp(a, "--id") == 0 && has) {
            live = true;
            if (!number(argv[++i], WM_ISLANDS_PER_PROGRAM - 1, &il.id)) {
                printf("notify: --id is 0-%d\n", WM_ISLANDS_PER_PROGRAM - 1);
                return 2;
            }
        } else if (a[0] == '-' && a[1] != '\0') {
            bad = true;                 /* an unknown option, or one without its value */
        } else if (plain == 0) {
            title = a;
            plain++;
        } else if (plain == 1) {
            text = a;
            plain++;
        } else {
            bad = true;
        }
    }
    if (title == NULL || bad) {
        usage();
        return 2;
    }
    if (!live) {
        int err = wm_notify(title, text, icon);
        if (err < 0) {
            printf("notify: %s\n", err == -ENOENT ? "no desktop to show it on" : error_name(err));
            return 1;
        }
        return 0;
    }
    if (!set_text(il.title, sizeof il.title, title, "title") ||
        !set_text(il.text, sizeof il.text, text, "text") ||
        !set_text(il.icon, sizeof il.icon, icon, "icon's name"))
        return 2;
    if (send_island() < 0)
        return 1;
    return live_loop();
}

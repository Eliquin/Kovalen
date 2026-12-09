/*
 * hello-window - the sample installed app (PLAN.md "After Stage F",
 * items 2-6). Not a system program: it is built and packed into
 * build/kapps/hello-window.kapp at build time (tests/make-kapps.py) and
 * only ever runs from /InstalledApps/hello-window, after `install`.
 *
 * It shows what an app does: it opens a window, reads a file of its own
 * folder (message.txt: read-only, root's, hashed with the program), and
 * keeps its data where data goes - in the person's home,
 * ~/AppData/hello-window/starts.txt, never in its folder.
 *
 *   hello-window              the window (Esc or the close box ends it)
 *   hello-window --selftest   no window: read the message, count the
 *                             start, print both; exit 0 (the tests)
 */
#include "kovalen.h"
#include "security.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"

#define NAME "hello-window"

static char message[128] = "(the message file is missing)";
static unsigned starts;
static char data_path[FILE_PATH_MAX] = "(none)";

/* This app's folder, from the list of installed apps. */
static bool my_folder(char *out, size_t size)
{
    static struct security_app list[32];
    long n = security_apps(list, 32);
    for (long i = 0; i < n && i < 32; i++)
        if (strcmp(list[i].name, NAME) == 0) {
            snprintf(out, size, "%s", list[i].path);
            return true;
        }
    return false;
}

static void read_message(void)
{
    char folder[FILE_PATH_MAX], path[FILE_PATH_MAX];
    if (!my_folder(folder, sizeof folder))
        return;
    snprintf(path, sizeof path, "%s/message.txt", folder);
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return;
    long n = file_read(h, message, sizeof message - 1);
    handle_close(h);
    if (n < 0)
        n = 0;
    message[n] = '\0';
    char *nl = strchr(message, '\n');
    if (nl != NULL)
        *nl = '\0';
}

/* ~/AppData/hello-window/starts.txt: one more start. */
static void count_start(void)
{
    struct account_entry me;
    if (identity(&me) < 0)
        return;
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, "/home/%s/AppData", me.name);
    dir_create(path);
    snprintf(path, sizeof path, "/home/%s/AppData/" NAME, me.name);
    dir_create(path);
    snprintf(path, sizeof path, "/home/%s/AppData/" NAME "/starts.txt", me.name);
    snprintf(data_path, sizeof data_path, "/home/%s/AppData/" NAME, me.name);
    char text[32] = "";
    int h = file_open(path, FILE_READ);
    if (h >= 0) {
        long n = file_read(h, text, sizeof text - 1);
        text[n > 0 ? n : 0] = '\0';
        handle_close(h);
    }
    starts = 0;
    for (const char *p = text; *p >= '0' && *p <= '9' && starts < 100000000; p++)
        starts = starts * 10 + (unsigned)(*p - '0');
    starts++;
    h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h >= 0) {
        snprintf(text, sizeof text, "%u\n", starts);
        file_write(h, text, strlen(text));
        handle_close(h);
    }
}

static void draw(struct gfx_surface *s)
{
    gfx_fill_rect(s, gfx_surface_rect(s), gfx_rgb(36, 52, 84));
    const struct gfx_font *big = gfx_font_get(GFX_FONT_SANS_BOLD, 20);
    const struct gfx_font *small = gfx_font_get(GFX_FONT_SANS, 13);
    gfx_draw_text(s, big, 24, 28, message, gfx_rgb(255, 255, 255));
    char line[96];
    snprintf(line, sizeof line, "Started %u time%s on this account.", starts,
             starts == 1 ? "" : "s");
    gfx_draw_text(s, small, 24, 70, line, gfx_rgb(200, 210, 230));
    gfx_draw_text(s, small, 24, 94, "Installed from one .kapp file; its data is in "
                  "~/AppData/" NAME ".", gfx_rgb(200, 210, 230));
}

int main(int argc, char **argv)
{
    read_message();
    count_start();
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0) {
        printf(NAME ": %s (start %u)\ndata: %s\n", message, starts, data_path);
        return strcmp(message, "Hello from an installed app!") == 0 && starts > 0 ? 0 : 1;
    }
    int err;
    struct wm_window *w = wm_window_open("Hello Window", 460, 130, 0, "app", &err);
    if (w == NULL) {
        printf(NAME ": no window (%s)\n", error_name(err));
        return 1;
    }
    draw(wm_window_surface(w));
    wm_window_present(w, NULL, 0);
    for (;;) {
        struct wm_event e;
        if (wm_wait_event(&e, TIMEOUT_FOREVER) <= 0 || e.type == WM_EVENT_CLOSE ||
            e.type == WM_EVENT_GONE)
            break;
        if (e.type == WM_EVENT_KEY && e.input.key == KEY_ESCAPE &&
            e.input.action == KEY_ACTION_PRESS)
            break;
        if (e.type == WM_EVENT_RESIZE) {
            draw(wm_window_surface(w));
            wm_window_present(w, NULL, 0);
        }
    }
    wm_window_close(w);
    return 0;
}

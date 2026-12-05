/*
 * traydemo - puts an icon in the panel's tray and answers its clicks.
 *
 *   traydemo [ICON [TOOLTIP]]      default: the "info" icon
 *
 * The smallest program that uses the tray (wm_tray_set): no window at
 * all, only an icon. A left click shows a notification saying so; a
 * right click takes the icon away and ends the program. It is here to
 * try the tray and to show how a background program uses it.
 */
#include "kovalen.h"
#include "wm/wm.h"

int main(int argc, char **argv)
{
    const char *icon = argc > 1 ? argv[1] : "info";
    const char *tip = argc > 2 ? argv[2] : "Tray demo - left click: hello, right click: quit";
    int err = wm_tray_set(0, icon, tip);
    if (err < 0) {
        printf("traydemo: no tray (%d) - is the desktop running?\n", err);
        return 1;
    }
    printf("traydemo: the icon is in the tray (the chevron on the panel)\n");
    unsigned clicks = 0;
    for (;;) {
        struct wm_event e;
        int r = wm_wait_event(&e, TIMEOUT_FOREVER);
        if (r < 0 || e.type == WM_EVENT_GONE)
            return 0;
        if (r == 0 || e.type != WM_EVENT_TRAY)
            continue;
        if (e.button == BUTTON_RIGHT) {
            wm_tray_remove(0);
            return 0;
        }
        char text[64];
        clicks++;
        snprintf(text, sizeof text, "Clicked %u time%s.", clicks, clicks == 1 ? "" : "s");
        wm_notify("Tray demo", text, icon);
    }
}

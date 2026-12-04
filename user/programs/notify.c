/*
 * notify - show a notification on the desktop.
 *
 *   run notify TITLE [TEXT] [-i ICON]
 *
 * A toast in the corner of the screen for a few seconds, kept in the
 * panel bell's list. ICON names a picture in /res ("info" for
 * /res/info.bmp - the default). For scripts and programs that have no window of their own:
 *
 *   run notify "Copy finished" "big.iso is on the stick"
 */
#include "learnos.h"
#include "wm/wm.h"

int main(int argc, char **argv)
{
    const char *title = NULL, *text = "", *icon = "info";
    int plain = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) {
            icon = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            title = NULL;
            plain = 99;
            break;
        } else if (plain == 0) {
            title = argv[i];
            plain++;
        } else if (plain == 1) {
            text = argv[i];
            plain++;
        } else {
            plain = 99;
        }
    }
    if (title == NULL || plain > 2) {
        printf("usage: notify TITLE [TEXT] [-i ICON]\n");
        return 2;
    }
    int err = wm_notify(title, text, icon);
    if (err < 0) {
        printf("notify: %s\n", err == -ENOENT ? "no desktop to show it on" : error_name(err));
        return 1;
    }
    return 0;
}

/*
 * panel_items_test.c - host checks of the panel's item list
 * (user/lib/panel_items.c, shell stage 2): the defaults, forgiving
 * reading of hand-edited values, formatting back, moving and hiding,
 * and a few hundred thousand random values and edits that must always
 * keep every item exactly once. Built with -Wall -Wextra -Werror and
 * ASan/UBSan (make panel-items-host-test).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "panel_items.h"

static int failures, checks;

#define CHECK(c)                                                              \
    do {                                                                      \
        checks++;                                                             \
        if (!(c)) {                                                           \
            failures++;                                                       \
            printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #c);             \
        }                                                                     \
    } while (0)

static void zone_is(const struct panel_items *p, int zone, const char *want)
{
    char out[256];
    CHECK(panel_items_format(p, zone, out, sizeof out) == 0);
    if (strcmp(out, want) != 0) {
        failures++;
        printf("FAILED zone %d: \"%s\", wanted \"%s\"\n", zone, out, want);
    }
    checks++;
}

static void defaults(void)
{
    struct panel_items p;
    panel_items_default(&p);
    CHECK(panel_items_valid(&p));
    zone_is(&p, PANEL_START, "apps windows");
    zone_is(&p, PANEL_CENTRE, "clock");
    zone_is(&p, PANEL_END, "tray keyboard power battery network volume transfers bell desktop");
    zone_is(&p, PANEL_ZONES, "");
    for (int i = 0; i < PANEL_ITEM_COUNT; i++) {
        CHECK(panel_items_shown(&p, i));
        const struct panel_item_info *in = panel_item_info(i);
        CHECK(in != NULL && in->name[0] != '\0' && in->title[0] != '\0');
        CHECK(panel_item_find(in->name, strlen(in->name)) == i);
    }
    CHECK(panel_item_info(-1) == NULL && panel_item_info(PANEL_ITEM_COUNT) == NULL);
    CHECK(panel_item_find("clocks", 6) == -1 && panel_item_find("cloc", 4) == -1);
}

static void forgiving(void)
{
    struct panel_items p;
    /* Unknown names skipped, a name twice counts once, commas and tabs
     * separate, items named nowhere go to their own zone, before the
     * first item that follows them there by default (else at its end). */
    panel_items_read(&p, "  clock,,apps\twidget-from-2030 apps ", "", "bell volume", "tray apps nothing");
    CHECK(panel_items_valid(&p));
    zone_is(&p, PANEL_START, "clock apps windows");
    zone_is(&p, PANEL_CENTRE, "");
    zone_is(&p, PANEL_END,
            "transfers bell tray keyboard power battery network volume desktop");
    /* Applications can't be hidden, whatever the file says. */
    zone_is(&p, PANEL_ZONES, "tray");
    CHECK(panel_items_shown(&p, PANEL_ITEM_APPS));
    CHECK(!panel_items_shown(&p, PANEL_ITEM_TRAY));
    /* An item placed in an earlier zone stays there; a zone given
     * (even empty) is not filled with its defaults. */
    panel_items_read(&p, NULL, "apps", "apps clock", NULL);
    zone_is(&p, PANEL_START, "apps windows");
    zone_is(&p, PANEL_CENTRE, "");
    zone_is(&p, PANEL_END,
            "clock tray keyboard power battery network volume transfers bell desktop");
    /* A panel saved before TR3 gets Transfers before the bell, not after
     * the desktop strip at the far end; with the bell moved away, before
     * the next one that follows (the strip). */
    panel_items_read(&p, "apps windows", "clock",
                     "tray keyboard power battery network volume bell desktop", "");
    zone_is(&p, PANEL_END, "tray keyboard power battery network volume transfers bell desktop");
    panel_items_read(&p, "apps windows bell", "clock",
                     "tray keyboard power battery network volume desktop", "");
    zone_is(&p, PANEL_START, "apps windows bell");
    zone_is(&p, PANEL_END, "tray keyboard power battery network volume transfers desktop");
    CHECK(panel_items_valid(&p));
}

static void edits(void)
{
    struct panel_items p;
    panel_items_default(&p);
    CHECK(panel_items_move(&p, PANEL_ITEM_CLOCK, PANEL_END, 0) == 0);
    zone_is(&p, PANEL_CENTRE, "");
    zone_is(&p, PANEL_END, "clock tray keyboard power battery network volume transfers bell desktop");
    CHECK(panel_items_move(&p, PANEL_ITEM_CLOCK, PANEL_END, 99) == 0);
    zone_is(&p, PANEL_END, "tray keyboard power battery network volume transfers bell desktop clock");
    CHECK(panel_items_move(&p, PANEL_ITEM_BELL, PANEL_START, -1) == 0);
    zone_is(&p, PANEL_START, "apps windows bell");
    CHECK(panel_items_move(&p, PANEL_ITEM_WINDOWS, PANEL_START, 0) == 0);
    zone_is(&p, PANEL_START, "windows apps bell");
    enum panel_zone z;
    int at;
    panel_items_where(&p, PANEL_ITEM_BELL, &z, &at);
    CHECK(z == PANEL_START && at == 2);
    CHECK(panel_items_move(&p, PANEL_ITEM_COUNT, PANEL_END, 0) == -EINVAL);
    CHECK(panel_items_move(&p, -1, PANEL_END, 0) == -EINVAL);
    CHECK(panel_items_move(&p, PANEL_ITEM_BELL, PANEL_ZONES, 0) == -EINVAL);
    CHECK(panel_items_set_hidden(&p, PANEL_ITEM_APPS, true) == -EPERM);
    CHECK(panel_items_set_hidden(&p, PANEL_ITEM_APPS, false) == 0);
    CHECK(panel_items_set_hidden(&p, PANEL_ITEM_VOLUME, true) == 0);
    CHECK(panel_items_set_hidden(&p, PANEL_ITEM_BELL, true) == 0);
    zone_is(&p, PANEL_ZONES, "volume bell");
    CHECK(panel_items_set_hidden(&p, 77, true) == -EINVAL);
    CHECK(panel_items_valid(&p));
    /* Round trip through the four values. */
    char v[PANEL_ZONES + 1][256];
    for (int i = 0; i <= PANEL_ZONES; i++)
        CHECK(panel_items_format(&p, i, v[i], sizeof v[i]) == 0);
    struct panel_items q;
    panel_items_read(&q, v[0], v[1], v[2], v[3]);
    for (int i = 0; i <= PANEL_ZONES; i++)
        zone_is(&q, i, v[i]);
    /* Too small a buffer: refused, the output empty. */
    char tiny[8] = "xxxxxxx";
    CHECK(panel_items_format(&p, PANEL_END, tiny, sizeof tiny) == -E2BIG && tiny[0] == '\0');
    CHECK(panel_items_format(&p, PANEL_END, tiny, 0) == -E2BIG);
}

/* Random text and random edits: the arrangement stays valid. */
static void random_values(void)
{
    static const char *const words[] = { "apps", "windows", "clock", "tray", "keyboard",
                                         "power", "battery", "network", "volume", "bell",
                                         "desktop", "x", "", "appsapps", ",", " ", "\t" };
    srand(12345);
    for (int round = 0; round < 200000; round++) {
        char lists[4][128];
        for (int l = 0; l < 4; l++) {
            lists[l][0] = '\0';
            int n = rand() % 12;
            for (int k = 0; k < n; k++) {
                strcat(lists[l], words[rand() % (int)(sizeof words / sizeof words[0])]);
                strcat(lists[l], rand() % 3 ? " " : ",");
            }
        }
        struct panel_items p;
        panel_items_read(&p, rand() % 5 ? lists[0] : NULL, rand() % 5 ? lists[1] : NULL,
                         rand() % 5 ? lists[2] : NULL, lists[3]);
        if (!panel_items_valid(&p)) {
            failures++;
            printf("FAILED: invalid after reading round %d\n", round);
            return;
        }
        for (int e = 0; e < 4; e++) {
            int item = rand() % (PANEL_ITEM_COUNT + 2) - 1;
            if (rand() % 2)
                (void)panel_items_move(&p, item, (enum panel_zone)(rand() % (PANEL_ZONES + 1)),
                                       rand() % 15 - 2);
            else
                (void)panel_items_set_hidden(&p, item, rand() % 2);
        }
        if (!panel_items_valid(&p)) {
            failures++;
            printf("FAILED: invalid after edits round %d\n", round);
            return;
        }
        checks += 2;
    }
}

static void shape(void)
{
    struct panel_shape sh;
    panel_shape_read(&sh, "left", 10, 9999, false, true, -3);
    CHECK(sh.edge == PANEL_EDGE_LEFT && panel_edge_vertical(sh.edge));
    CHECK(sh.height == PANEL_HEIGHT_MIN && sh.width == PANEL_SIZE_MAX);
    CHECK(!sh.locked && sh.autohide && sh.gap == 0);
    CHECK(panel_shape_thickness(&sh) == PANEL_SIZE_MAX);
    panel_shape_read(&sh, "sideways", 40, 60, true, false, 99);
    CHECK(sh.edge == PANEL_EDGE_TOP && sh.height == 40 && sh.width == 60 && sh.gap == PANEL_GAP_MAX);
    CHECK(panel_shape_thickness(&sh) == 40);
    panel_shape_read(&sh, NULL, PANEL_HEIGHT_DEFAULT, PANEL_WIDTH_DEFAULT, true, false,
                     PANEL_GAP_DEFAULT);
    CHECK(sh.edge == PANEL_EDGE_TOP && sh.height == 28 && sh.gap == 4);
    for (int e = 0; e < PANEL_EDGES; e++) {
        panel_shape_read(&sh, panel_edge_name((enum panel_edge)e), 28, 56, true, false, 4);
        CHECK((int)sh.edge == e);
    }
    CHECK(panel_size_clamp(PANEL_EDGE_BOTTOM, 0) == PANEL_HEIGHT_MIN);
    CHECK(panel_size_clamp(PANEL_EDGE_RIGHT, 0) == PANEL_WIDTH_MIN);
    CHECK(panel_size_clamp(PANEL_EDGE_TOP, (int64_t)1 << 40) == PANEL_SIZE_MAX);
    CHECK(panel_size_clamp(PANEL_EDGE_TOP, 200) == 200);
    CHECK(strcmp(panel_edge_name(PANEL_EDGES), "top") == 0);
}

int main(void)
{
    shape();
    defaults();
    forgiving();
    edits();
    random_values();
    if (failures != 0) {
        printf("panel items: %d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("panel items: all %d checks passed\n", checks);
    return 0;
}

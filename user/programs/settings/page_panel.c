/*
 * page_panel.c - Personalization > Panel: which items the Pantheon panel
 * shows, and where (shell stage 2, the owner's request of 23 December
 * 2026: "a user can rearrange the items order in the taskbar, or hide
 * and show items").
 *
 * The panel has three parts - left, centre and right - and each item
 * (Applications, the open apps, the clock, the tray, the keyboard
 * layout, the power menu, the battery, the network, the sound, the
 * notifications, the show-desktop strip) sits in one of them at one
 * place, shown or hidden. This page lists the three parts in order; each
 * item's row has "earlier" and "later" buttons, a Left / Centre / Right
 * choice and a Show switch. It writes [panel] in desktop.conf through
 * panel_items.h - the same code the desktop reads it with - and the
 * desktop follows within two seconds.
 *
 * Applications can't be hidden (without it a mouse can't start an app);
 * its switch is shown on and greyed, with the reason. The battery,
 * network and sound are drawn only when the computer has one; the row
 * says so.
 *
 * Agents may read this page (the meaning tree names every control) but
 * not change it: the panel is the person's (docs/AI.md 3.1; shell stage
 * 4 is the rest of the AI side). Every control here is KUI_PERSON_ONLY,
 * and update() refuses an agent's message again if one gets past kui.
 */
#include "settingsapp.h"
#include "panel_items.h"

enum { ID_EARLIER = 1, ID_LATER, ID_ZONE, ID_SHOW, ID_RESET };

static const char *const zone_titles[PANEL_ZONES] = { "Left", "Centre", "Right" };

static void current(struct panel_items *p)
{
    panel_items_read(p, settings_get_string(app.desktop, "panel", "start", NULL),
                     settings_get_string(app.desktop, "panel", "centre", NULL),
                     settings_get_string(app.desktop, "panel", "end", NULL),
                     settings_get_string(app.desktop, "panel", "hidden", ""));
}

/* Write all four keys (they are one arrangement). */
static bool save(const struct panel_items *p)
{
    static const char *const keys[PANEL_ZONES + 1] = { "start", "centre", "end", "hidden" };
    for (int z = 0; z <= PANEL_ZONES; z++) {
        char value[256];
        if (panel_items_format(p, z, value, sizeof value) < 0 ||
            settings_set_string(app.desktop, "panel", keys[z], value) < 0) {
            app_toast(true, "The panel's arrangement could not be written.");
            return false;
        }
    }
    return app_save_desktop();
}

static bool present_elsewhere(int item)
{
    return item == PANEL_ITEM_BATTERY || item == PANEL_ITEM_NETWORK || item == PANEL_ITEM_VOLUME;
}

static void item_row(kui_ui *ui, const struct panel_items *p, enum panel_zone zone, int index,
                     bool can_save)
{
    int item = p->order[zone][index];
    const struct panel_item_info *in = panel_item_info(item);
    char detail[160];
    snprintf(detail, sizeof detail, "%s%s", in->about,
             !in->can_hide ? ". Always shown"
             : present_elsewhere(item) ? ". Shown when the computer has one" : "");
    uint32_t person = KUI_PERSON_ONLY | (can_save ? 0 : KUI_DISABLED);
    part_row_open(ui, in->title, detail);
    char name[96];
    snprintf(name, sizeof name, "Move %s earlier", in->title);
    kui_button(ui, "\u2039", .key = kui_key("earlier"), .name = name,
               .msg = PMC(ID_EARLIER, item), .flags = person | (index == 0 ? KUI_DISABLED : 0));
    snprintf(name, sizeof name, "Move %s later", in->title);
    kui_button(ui, "\u203A", .key = kui_key("later"), .name = name,
               .msg = PMC(ID_LATER, item),
               .flags = person | (index == p->count[zone] - 1 ? KUI_DISABLED : 0));
    snprintf(name, sizeof name, "%s's place", in->title);
    kui_segmented(ui, .key = kui_key("zone"), .name = name) {
        for (int z = 0; z < PANEL_ZONES; z++)
            kui_segment(ui, zone_titles[z], KUI_KEY_N("z", (uint64_t)z), .checked = z == (int)zone,
                        .msg = PMC(ID_ZONE, item * 4 + z), .flags = person);
    }
    snprintf(name, sizeof name, "Show %s", in->title);
    kui_switch(ui, "", .key = kui_key("ctl"), .name = name,
               .checked = panel_items_shown(p, item), .msg = PMC(ID_SHOW, item),
               .flags = person | (in->can_hide ? 0 : KUI_DISABLED));
    part_close(ui);
}

static void view(kui_ui *ui)
{
    struct panel_items p;
    current(&p);
    bool can_save = app.desktop != NULL;
    int shown = 0;
    for (int i = 0; i < PANEL_ITEM_COUNT; i++)
        shown += panel_items_shown(&p, i);
    char line[96];
    snprintf(line, sizeof line, "%d of %d items shown. Arrange them below; the panel follows "
                                "at once", shown, PANEL_ITEM_COUNT);
    part_hero(ui, ICON_APPEARANCE, "Panel", line, DOT_NONE);

    for (int z = 0; z < PANEL_ZONES; z++) {
        char heading[48];
        snprintf(heading, sizeof heading, "%s of the panel", zone_titles[z]);
        part_heading(ui, heading);
        part_card_open(ui, panel_zone_name((enum panel_zone)z));
        if (p.count[z] == 0)
            part_value(ui, "Nothing here", "Move an item here with its Left / Centre / Right "
                                           "choice", NULL);
        for (int i = 0; i < p.count[z]; i++) {
            if (i > 0)
                part_line(ui);
            item_row(ui, &p, (enum panel_zone)z, i, can_save);
        }
        part_close(ui);
    }

    part_heading(ui, "Start again");
    part_card_open(ui, "reset");
    part_row_open(ui, "Usual arrangement", "Every item shown, where Kovalen puts it");
    kui_button(ui, "Reset", .key = kui_key("ctl"), .msg = PM(ID_RESET),
               .flags = KUI_PERSON_ONLY | (can_save ? 0 : KUI_DISABLED));
    part_close(ui);
    part_close(ui);
    part_note(ui, "Only you can change the panel; an assistant can read how it is arranged. "
                  "In the Classic layout the taskbar keeps its own order.");
}

static void update(int id, int choice, const struct kui_msg *m)
{
    if (m->source != KUI_SOURCE_PERSON) {
        /* (kui refuses an agent's press first: KUI_PERSON_ONLY) */
        app_toast(true, "Only the person can change the panel.");
        return;
    }
    if (app.desktop == NULL)
        return;
    struct panel_items p;
    current(&p);
    int item = id == ID_ZONE ? choice / 4 : choice;
    enum panel_zone zone;
    int at;
    int e = 0;
    switch (id) {
    case ID_EARLIER:
    case ID_LATER:
        panel_items_where(&p, item, &zone, &at);
        if (zone == PANEL_ZONES)
            return;
        if (id == ID_EARLIER && at == 0)
            return;
        e = panel_items_move(&p, item, zone, id == ID_EARLIER ? at - 1 : at + 1);
        break;
    case ID_ZONE:
        panel_items_where(&p, item, &zone, &at);
        if ((int)zone == choice % 4 || choice % 4 >= PANEL_ZONES)
            return;
        e = panel_items_move(&p, item, (enum panel_zone)(choice % 4), -1);
        break;
    case ID_SHOW:
        e = panel_items_set_hidden(&p, item, m->value == 0);
        if (e == -EPERM) {
            app_toast(true, "Applications is always shown: without it a mouse can't start an app.");
            return;
        }
        break;
    case ID_RESET:
        panel_items_default(&p);
        break;
    default:
        return;
    }
    if (e == 0)
        save(&p);
}

const struct page page_panel = {
    .name = "Panel",
    .key = "personalisation/panel",
    .aliases = "panel|taskbar",
    .keywords = "Taskbar=Left of the panel|Panel items=Left of the panel|"
                "Hide clock=Centre of the panel|Clock=Centre of the panel|"
                "Rearrange=Left of the panel|Order=Left of the panel|"
                "Tray=Right of the panel|Notifications bell=Right of the panel|"
                "Show desktop=Right of the panel|Reset panel=Start again",
    .icon = ICON_APPEARANCE,
    .view = view,
    .update = update,
};

/*
 * menu.c - the right-click (context) menu, as a kui menu at a point.
 *
 *     .--------------------------------.
 *     |  Open                    Enter |    the default action first
 *     |  Open with               >     |    a submenu
 *     |  ----------------------------  |
 *     |  Cut                    Ctrl+X |
 *     |  Copy                   Ctrl+C |    greyed out: can't be done here
 *     |  ...                           |
 *     |  Move to Trash          Delete |
 *     |  Properties          Alt+Enter |
 *     '--------------------------------'
 *
 * main.c builds the items (struct menu_item, files.h) and hands them to
 * menu_show; they are copied here and described as a kui menu (kui's look,
 * DEFAULT_LOOK batch 5) until one is chosen or the menu is dismissed.
 * kui does the rest: it opens where it was asked, moved to stay inside the
 * window, takes the keys (Up / Down, Home / End, Enter, Esc, Left /
 * Right, an item's first letter), and a click outside closes it without
 * doing anything else - so clicking away is always safe.
 *
 * THE TOOL ROW (the owner's design, 25 December 2026): an item's menu
 * starts with a row of icon buttons - Cut, Copy, Paste (a folder), Rename,
 * Move to Trash - each named in the meaning tree and with its name as a
 * tooltip; Tab reaches them, Up / Down move along the items. Items show
 * their icon (.mark) in the leading column.
 *
 * SUBMENUS (one level): an item with a submenu opens it beside it (on
 * hover, Right or Enter); Left or Esc closes it again.
 *
 * Each menu opened gets a new key (`generation`), so kui starts it afresh
 * with the keyboard on its first item. Items are named in the meaning
 * tree by their labels; a person_only item (deleting, emptying the
 * Trash, running a program, a terminal) is KUI_PERSON_ONLY: an agent's
 * press is refused with kui's reason.
 */
#include "files.h"

#define MIN_W        160                /* snug: as wide as its longest line */
#define MAX_ITEMS    24

static struct {
    bool             open;
    unsigned         generation;
    int32_t          x, y;
    struct menu_item items[MAX_ITEMS];
    int              count;
    struct menu_tool tools[MENU_TOOLS_MAX];
    int              tool_count;
    menu_chosen      chosen;
    int              submenu;           /* the item whose submenu is open, -1 */
    char             name[48];
} menu = { .submenu = -1 };

void menu_show(int32_t x, int32_t y, const struct menu_item *items, int count,
               menu_chosen chosen, const char *name)
{
    menu_show_tools(x, y, NULL, 0, items, count, chosen, name);
}

void menu_show_tools(int32_t x, int32_t y, const struct menu_tool *tools, int tool_count,
                     const struct menu_item *items, int count, menu_chosen chosen,
                     const char *name)
{
    if (tools == NULL || tool_count < 0)
        tool_count = 0;
    if (tool_count > MENU_TOOLS_MAX)
        tool_count = MENU_TOOLS_MAX;
    for (int k = 0; k < tool_count; k++)
        menu.tools[k] = tools[k];
    menu.tool_count = tool_count;
    if (count > MAX_ITEMS)
        count = MAX_ITEMS;
    /* No separator first, last or twice in a row (an item left out
     * between two of them leaves them side by side). */
    menu.count = 0;
    for (int i = 0; i < count; i++) {
        bool separator = items[i].label == NULL;
        if (separator && (menu.count == 0 || menu.items[menu.count - 1].label == NULL))
            continue;
        menu.items[menu.count++] = items[i];
    }
    while (menu.count > 0 && menu.items[menu.count - 1].label == NULL)
        menu.count--;
    if (menu.count == 0)
        return;
    menu.open = true;
    menu.generation++;
    menu.x = x;
    menu.y = y;
    menu.chosen = chosen;
    menu.submenu = -1;
    strlcpy(menu.name, name != NULL ? name : "Menu", sizeof menu.name);
}

bool menu_is_open(void)
{
    return menu.open;
}

void menu_close(void)
{
    menu.open = false;
    menu.submenu = -1;
}

static kui_id menu_id(void)
{
    return kui_child_id(kui_child_id(0, kui_key("kui-root")),
                        kui_key_n("menu", menu.generation));
}

kui_id menu_item_id(int n)
{
    return kui_child_id(menu_id(), kui_key_n("item", (uint64_t)n));
}

kui_id menu_tool_id(int n)
{
    return kui_child_id(kui_child_id(menu_id(), kui_key("tools")),
                        kui_key_n("tool", (uint64_t)n));
}

kui_id submenu_item_id(int n)
{
    return kui_child_id(kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                     kui_key_n("submenu", menu.generation)),
                        kui_key_n("item", (uint64_t)n));
}

int menu_find(int action)
{
    for (int i = 0; menu.open && i < menu.count; i++)
        if (menu.items[i].label != NULL && menu.items[i].submenu == NULL &&
            menu.items[i].action == action)
            return i;
    return -1;
}

int menu_tool_find(int action)
{
    for (int k = 0; menu.open && k < menu.tool_count; k++)
        if (menu.tools[k].action == action)
            return k;
    return -1;
}

int submenu_find(int parent, int action)
{
    if (!menu.open || parent < 0 || parent >= menu.count || menu.items[parent].submenu == NULL)
        return -1;
    const struct menu_item *sub = menu.items[parent].submenu;
    for (int i = 0; i < menu.items[parent].submenu_count; i++)
        if (sub[i].label != NULL && sub[i].action == action)
            return i;
    return -1;
}

static void item(kui_ui *ui, const struct menu_item *it, int n, uint32_t msg, bool submenu_open)
{
    if (it->label == NULL) {
        kui_menu_separator(ui);
        return;
    }
    uint32_t flags = (it->enabled ? 0 : KUI_DISABLED) | (it->person_only ? KUI_PERSON_ONLY : 0);
    if (it->submenu != NULL) {
        kui_menu_item(ui, it->label, KUI_KEY_N("item", (uint64_t)n),
                      .variant = KUI_MENU_ITEM_SUBMENU, .msg = MSG_SUBMENU, .value = n,
                      .checked = submenu_open, .flags = flags, .mark = it->mark);
        return;
    }
    kui_menu_item(ui, it->label, KUI_KEY_N("item", (uint64_t)n), .msg = msg, .value = n,
                  .detail = it->shortcut, .checked = it->checked, .flags = flags,
                  .mark = it->mark,
                  .font = it->bold ? KUI_FONT(KUI_F_STRONG) : 0,
                  .color = it->danger && it->enabled ? KUI_TOKEN(KUI_C_DANGER) : (struct kui_color){ 0 });
}

void menu_view(kui_ui *ui)
{
    if (!menu.open)
        return;
    uint64_t key = kui_key_n("menu", menu.generation);
    kui_menu(ui, .key = key, .placement = KUI_PLACE_AT, .at_x = menu.x, .at_y = menu.y,
             .msg = MSG_MENU, .min_width = MIN_W, .name = menu.name) {
        if (menu.tool_count > 0) {
            kui_row(ui, .key = kui_key("tools"), .gap = 2, .name = "Tools") {
                for (int k = 0; k < menu.tool_count; k++) {
                    const struct menu_tool *t = &menu.tools[k];
                    uint32_t flags = (t->enabled ? 0 : KUI_DISABLED) |
                                     (t->person_only ? KUI_PERSON_ONLY : 0);
                    kui_button(ui, "", KUI_KEY_N("tool", (uint64_t)k),
                               .variant = KUI_BUTTON_ICON, .mark = t->mark, .name = t->name,
                               .tooltip = t->name, .msg = MSG_MENU_TOOL, .value = k,
                               .flags = flags, .width = KUI_FIXED(36), .height = KUI_FIXED(32));
                }
            }
            kui_menu_separator(ui);
        }
        for (int i = 0; i < menu.count; i++)
            item(ui, &menu.items[i], i, MSG_MENU_ITEM, menu.submenu == i);
    }
    if (menu.submenu < 0 || menu.submenu >= menu.count ||
        menu.items[menu.submenu].submenu == NULL)
        return;
    const struct menu_item *parent = &menu.items[menu.submenu];
    kui_id anchor = kui_child_id(kui_child_id(kui_child_id(0, kui_key("kui-root")), key),
                                 kui_key_n("item", (uint64_t)menu.submenu));
    kui_menu(ui, .key = kui_key_n("submenu", menu.generation), .placement = KUI_PLACE_RIGHT,
             .anchor = anchor, .msg = MSG_SUBMENU_CLOSE, .min_width = 120,
             .name = parent->label) {
        for (int i = 0; i < parent->submenu_count; i++)
            item(ui, &parent->submenu[i], i, MSG_SUBMENU_ITEM, false);
    }
}

/* An item was chosen: the menu closes first (its action may open the
 * next one, or a box), then the action runs. */
static void choose(const struct menu_item *it)
{
    menu_chosen chosen = menu.chosen;
    int action = it->action;
    bool ok = it->enabled && it->label != NULL;
    menu_close();
    if (ok && chosen != NULL)
        chosen(action);
}

bool menu_update(const struct kui_msg *m)
{
    switch (m->msg) {
    case MSG_MENU:
        if (m->what == KUI_WHAT_CLOSE)
            menu_close();
        return true;
    case MSG_SUBMENU:
        if (menu.open && m->value >= 0 && m->value < menu.count &&
            menu.items[m->value].submenu != NULL && menu.items[m->value].enabled)
            menu.submenu = (int)m->value;
        return true;
    case MSG_SUBMENU_CLOSE:
        if (m->what == KUI_WHAT_CLOSE)
            menu.submenu = -1;
        return true;
    case MSG_MENU_ITEM:
        if (menu.open && m->value >= 0 && m->value < menu.count)
            choose(&menu.items[m->value]);
        return true;
    case MSG_MENU_TOOL:
        if (menu.open && m->value >= 0 && m->value < menu.tool_count) {
            const struct menu_tool *t = &menu.tools[m->value];
            menu_chosen chosen = menu.chosen;
            int action = t->action;
            bool ok = t->enabled;
            menu_close();
            if (ok && chosen != NULL)
                chosen(action);
        }
        return true;
    case MSG_SUBMENU_ITEM:
        if (menu.open && menu.submenu >= 0 && menu.submenu < menu.count) {
            const struct menu_item *parent = &menu.items[menu.submenu];
            if (m->value >= 0 && m->value < parent->submenu_count)
                choose(&parent->submenu[m->value]);
        }
        return true;
    default:
        return false;
    }
}

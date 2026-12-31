/*
 * tokens.h - every name a Kovalen UI theme gives a value to (docs/
 * DEFAULT_LOOK.md; res/themes/NAME.theme).
 *
 * One list, written once, as X-macros: the theme parser (theme.c), the
 * built-in dark theme, the enums below, the tests and - later - the
 * element catalogue a designer reads (TOOLKIT.md section 6c) all expand
 * it, so a name can't exist in one place and be missing in another.
 *
 *   KUI_COLOR(ID, "name", 0xAARRGGBB)   the dark default (alpha first here,
 *                                        as gfx's 0xAARRGGBB; the file
 *                                        writes #RRGGBBAA)
 *   KUI_SIZE(ID, "name", points)
 *   KUI_FONT(ID, "name", STYLE, size)   STYLE: SANS, SANS_BOLD, MONO
 *   KUI_MOTION(ID, "name", ms)
 *
 * Names only ever get added (at the end of their kind), never renamed or
 * removed: a theme written for an older toolkit must keep loading. The
 * defaults are dark.theme's values; tests/host/kui_test.c checks that the
 * file and this list agree.
 */
#ifndef KUI_TOKENS_H
#define KUI_TOKENS_H

#define KUI_COLOR_TOKENS(X)                                         \
    X(WINDOW,              "window",              0xFF2C2C2Cu)      \
    X(SIDEBAR,             "sidebar",             0xFF242424u)      \
    X(TOOLBAR,             "toolbar",             0xFF262626u)      \
    X(EDITOR,              "editor",              0xFF1E1E1Eu)      \
    X(CARD,                "card",                0xFF333333u)      \
    X(CARD_BORDER,         "card-border",         0x90505050u)      \
    X(DIALOG,              "dialog",              0xFF303030u)      \
    X(FLYOUT,              "flyout",              0xFA242424u)      \
    X(SEPARATOR,           "separator",           0x50808080u)      \
    X(TOOLBAR_LINE,        "toolbar-line",        0x60000000u)      \
    X(TEXT,                "text",                0xFFFFFFFFu)      \
    X(TEXT_2,              "text-2",              0xFFC5C5C5u)      \
    X(TEXT_3,              "text-3",              0xFF9A9A9Au)      \
    X(DISABLED,            "disabled",            0xFF808080u)      \
    X(HOVER,               "hover",               0x20FFFFFFu)      \
    X(PRESSED,             "pressed",             0x30FFFFFFu)      \
    X(MENU_HOVER,          "menu-hover",          0x22FFFFFFu)      \
    X(ACCENT,              "accent",              0xFF2D7DD2u)      \
    X(ACCENT_HOVER,        "accent-hover",        0xFF3B8BE0u)      \
    X(ACCENT_PRESSED,      "accent-pressed",      0xFF256CB8u)      \
    X(ON_ACCENT,           "on-accent",           0xFFFFFFFFu)      \
    X(FOCUS_RING,          "focus-ring",          0xD02D7DD2u)      \
    X(ROW_SELECTED,        "row-selected",        0x702D7DD2u)      \
    X(ROW_SELECTED_AWAY,   "row-selected-away",   0x20FFFFFFu)      \
    X(TILE_SELECTED,       "tile-selected",       0xB02D7DD2u)      \
    X(TEXT_SELECTION,      "text-selection",      0xA02D7DD2u)      \
    X(TEXT_SELECTION_AWAY, "text-selection-away", 0x30FFFFFFu)      \
    X(BOX,                 "box",                 0x0FFFFFFFu)      \
    X(BOX_HOVER,           "box-hover",           0x16FFFFFFu)      \
    X(BOX_FOCUSED,         "box-focused",         0xFF222222u)      \
    X(BOX_OFF,             "box-off",             0x0AFFFFFFu)      \
    X(BOX_EDGE,            "box-edge",            0x12FFFFFFu)      \
    X(BOX_BOTTOM,          "box-bottom",          0x8AFFFFFFu)      \
    X(FIELD,               "field",               0x40000000u)      \
    X(FIELD_BORDER,        "field-border",        0x60808080u)      \
    X(GOOD,                "good",                0xFF4CC36Eu)      \
    X(WARNING,             "warning",             0xFFF0B43Cu)      \
    X(DANGER,              "danger",              0xFFE54B4Bu)      \
    X(SCROLL_THUMB,        "scroll-thumb",        0x5CFFFFFFu)      \
    X(SCROLL_THUMB_NEAR,   "scroll-thumb-near",   0x80FFFFFFu)      \
    X(SCROLL_THUMB_DRAG,   "scroll-thumb-drag",   0xA0FFFFFFu)      \
    X(SCROLL_TRACK,        "scroll-track",        0x0AFFFFFFu)      \
    X(GRID_LINE,           "grid-line",           0x12FFFFFFu)      \
    X(CELL_LINE,           "cell-line",           0x28808080u)      \
    X(WEEKEND,             "weekend",             0x22000000u)      \
    X(RESOURCE_CPU,        "resource-cpu",        0xFF46CFF4u)      \
    X(RESOURCE_MEMORY,     "resource-memory",     0xFF9B8CFFu)      \
    X(RESOURCE_DISK,       "resource-disk",       0xFFF4B446u)      \
    X(RESOURCE_NETWORK,    "resource-network",    0xFF4FD18Bu)      \
    X(RESOURCE_GPU,        "resource-gpu",        0xFFFF7AA8u)      \
    X(RESOURCE_TEMPERATURE,"resource-temperature",0xFFFF8B66u)      \
    X(RESOURCE_SOUND,      "resource-sound",      0xFFE6E600u)      \
    X(RESOURCE_BATTERY,    "resource-battery",    0xFFC6F68Du)      \
    X(AGENT,               "agent",               0xFFA78BFAu)      \
    X(SUGGESTION,          "suggestion",          0x60A78BFAu)      \
    X(BUTTON,              "button",              0x14FFFFFFu)      \
    X(BUTTON_HOVER,        "button-hover",        0x26FFFFFFu)      \
    X(BUTTON_PRESSED,      "button-pressed",      0x30FFFFFFu)      \
    X(BUTTON_DANGER,       "button-danger",       0xFFC83C3Cu)      \
    X(BUTTON_DANGER_HOVER, "button-danger-hover", 0xFFD84848u)      \
    X(BUTTON_DANGER_PRESSED,"button-danger-pressed",0xFFA83030u)      \
    X(SWITCH_OFF,          "switch-off",          0x80787878u)      \
    X(SWITCH_KNOB,         "switch-knob",         0xFFFFFFFFu)      \
    X(SWITCH_KNOB_OFF,     "switch-knob-off",     0xFFA0A0A0u)      \
    X(TRACK,               "track",               0x38000000u)      \
    X(SLIDER_TRACK,        "slider-track",        0x30FFFFFFu)      \
    X(PROGRESS_TRACK,      "progress-track",      0x18FFFFFFu)      \
    X(KNOB,                "knob",                0xFFF4F4F4u)      \
    X(KNOB_OFF,            "knob-off",            0xFF909090u)      \
    X(KNOB_SHADOW,         "knob-shadow",         0x50000000u)      \
    X(LINK,                "link",                0xFF3B8BE0u)      \
    X(LINK_HOVER,          "link-hover",          0xFF6CA9ECu)      \
    X(ROW_CHOSEN,          "row-chosen",          0x0CFFFFFFu)      \
    X(DIM,                 "dim",                 0x80000000u)      \
    X(FLYOUT_SHADOW,       "flyout-shadow",       0x80000000u)      \
    X(DIALOG_SHADOW,       "dialog-shadow",       0x90000000u)      \
    X(TAB_CHOSEN,          "tab-chosen",          0x1CFFFFFFu)      \
    X(EMPTY_GLYPH,         "empty-glyph",         0xFF555558u)      \
    X(DIALOG_BORDER,       "dialog-border",       0xA0606060u)      \
    X(SHARE_GROUND,        "share-ground",        0xFF202020u)      \
    X(SHARE_FREE,          "share-free",          0xFF222222u)      \
    X(SHARE_LINE,          "share-line",          0xFF3A3A3Au)      \
    X(SHARE_LINE_HOT,      "share-line-hot",      0xFF555555u)      \
    X(PANEL,               "panel",               0xB8121212u)      \
    X(PANEL_EDGE,          "panel-edge",          0x50000000u)      \
    X(PANEL_PILL,          "panel-pill",          0x22FFFFFFu)      \
    X(TITLE_BAR,           "title-bar",           0xFF303030u)      \
    X(TITLE_BAR_AWAY,      "title-bar-away",      0xFF272727u)      \
    X(WINDOW_EDGE,         "window-edge",         0xC0000000u)      \
    X(WINDOW_EDGE_AWAY,    "window-edge-away",    0x90000000u)      \
    X(WINDOW_SHADOW,       "window-shadow",       0xA8000000u)      \
    X(WINDOW_SHADOW_AWAY,  "window-shadow-away",  0x60000000u)      \
    X(ISLAND,              "island",              0xF51C1C1Fu)      \
    X(ISLAND_EDGE,         "island-edge",         0x1AFFFFFFu)      \
    X(PRIVACY_EDGE,        "privacy-edge",        0xFFE5484Du)

#define KUI_SIZE_TOKENS(X)                                          \
    X(RADIUS,              "radius",              7)                \
    X(RADIUS_BOX,          "radius-box",          4)                \
    X(RADIUS_CARD,         "radius-card",         8)                \
    X(RADIUS_FLYOUT,       "radius-flyout",       8)                \
    X(RADIUS_DIALOG,       "radius-dialog",       12)               \
    X(RADIUS_ROW,          "radius-row",          5)                \
    X(BUTTON_HEIGHT,       "button-height",       30)               \
    X(BOX_HEIGHT,          "box-height",          32)               \
    X(CHECK,               "check",               20)               \
    X(RADIO,               "radio",               18)               \
    X(SWITCH_WIDTH,        "switch-width",        40)               \
    X(SWITCH_HEIGHT,       "switch-height",       22)               \
    X(TAB_HEIGHT,          "tab-height",          32)               \
    X(FOCUS_RING,          "focus-ring",          2)                \
    X(SCROLL_THIN,         "scroll-thin",         4)                \
    X(SCROLL_NEAR,         "scroll-near",         6)                \
    X(TOOLBAR_HEIGHT,      "toolbar-height",      48)               \
    X(STATUSBAR_HEIGHT,    "statusbar-height",    28)               \
    X(MENUBAR_HEIGHT,      "menubar-height",      30)               \
    X(MENU_ROW,            "menu-row",            28)               \
    X(SIDEBAR_WIDTH,       "sidebar-width",       200)              \
    X(NAV_ITEM_HEIGHT,     "nav-item-height",     36)               \
    X(NAV_ITEM_GAP,        "nav-item-gap",        4)                \
    X(MARGIN,              "margin",              12)               \
    X(ROW_HEIGHT,          "row-height",          28)               \
    X(HEADER_HEIGHT,       "header-height",       28)               \
    X(RADIUS_ISLAND,       "radius-island",       18)

#define KUI_FONT_TOKENS(X)                                          \
    X(CAPTION,             "caption",             SANS,      11)    \
    X(BODY,                "body",                SANS,      13)    \
    X(STRONG,              "strong",              SANS_BOLD, 13)    \
    X(SUBTITLE,            "subtitle",            SANS_BOLD, 16)    \
    X(TITLE,               "title",               SANS_BOLD, 20)    \
    X(DISPLAY,             "display",             SANS_BOLD, 28)    \
    X(MONO,                "mono",                MONO,      14)

#define KUI_MOTION_TOKENS(X)                                        \
    X(SHORT,               "short",               120)              \
    X(LONG,                "long",                250)

/* KUI_C_WINDOW, KUI_S_RADIUS, KUI_F_BODY, KUI_M_SHORT ...: a prefix per
 * kind, since one name (focus-ring) is both a colour and a size. */
#define KUI_C_ENUM(ID, ...) KUI_C_##ID,
#define KUI_S_ENUM(ID, ...) KUI_S_##ID,
#define KUI_F_ENUM(ID, ...) KUI_F_##ID,
#define KUI_M_ENUM(ID, ...) KUI_M_##ID,
enum kui_color_token  { KUI_COLOR_TOKENS(KUI_C_ENUM) KUI_COLOR_COUNT };
enum kui_size_token   { KUI_SIZE_TOKENS(KUI_S_ENUM) KUI_SIZE_COUNT };
enum kui_font_token   { KUI_FONT_TOKENS(KUI_F_ENUM) KUI_FONT_COUNT };
enum kui_motion_token { KUI_MOTION_TOKENS(KUI_M_ENUM) KUI_MOTION_COUNT };
#undef KUI_C_ENUM
#undef KUI_S_ENUM
#undef KUI_F_ENUM
#undef KUI_M_ENUM

#endif

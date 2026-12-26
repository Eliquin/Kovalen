/* key_names.c - see key_names.h. */
#include "lib/key_names.h"
#include "abi/input.h"

static const char *const names[KEY_CODE_END] = {
    [KEY_NONE] = "none",
    [KEY_A] = "A", [KEY_B] = "B", [KEY_C] = "C", [KEY_D] = "D", [KEY_E] = "E",
    [KEY_F] = "F", [KEY_G] = "G", [KEY_H] = "H", [KEY_I] = "I", [KEY_J] = "J",
    [KEY_K] = "K", [KEY_L] = "L", [KEY_M] = "M", [KEY_N] = "N", [KEY_O] = "O",
    [KEY_P] = "P", [KEY_Q] = "Q", [KEY_R] = "R", [KEY_S] = "S", [KEY_T] = "T",
    [KEY_U] = "U", [KEY_V] = "V", [KEY_W] = "W", [KEY_X] = "X", [KEY_Y] = "Y",
    [KEY_Z] = "Z",
    [KEY_1] = "1", [KEY_2] = "2", [KEY_3] = "3", [KEY_4] = "4", [KEY_5] = "5",
    [KEY_6] = "6", [KEY_7] = "7", [KEY_8] = "8", [KEY_9] = "9", [KEY_0] = "0",
    [KEY_ENTER] = "Enter", [KEY_ESCAPE] = "Esc", [KEY_BACKSPACE] = "Backspace",
    [KEY_TAB] = "Tab", [KEY_SPACE] = "Space", [KEY_MINUS] = "Minus",
    [KEY_EQUAL] = "Equal", [KEY_LEFT_BRACKET] = "LeftBracket",
    [KEY_RIGHT_BRACKET] = "RightBracket", [KEY_BACKSLASH] = "Backslash",
    [KEY_SEMICOLON] = "Semicolon", [KEY_APOSTROPHE] = "Apostrophe",
    [KEY_GRAVE] = "Grave", [KEY_COMMA] = "Comma", [KEY_PERIOD] = "Period",
    [KEY_SLASH] = "Slash", [KEY_102ND] = "ISO-Extra", [KEY_CAPS_LOCK] = "CapsLock",
    [KEY_F1] = "F1", [KEY_F2] = "F2", [KEY_F3] = "F3", [KEY_F4] = "F4",
    [KEY_F5] = "F5", [KEY_F6] = "F6", [KEY_F7] = "F7", [KEY_F8] = "F8",
    [KEY_F9] = "F9", [KEY_F10] = "F10", [KEY_F11] = "F11", [KEY_F12] = "F12",
    [KEY_PRINT_SCREEN] = "PrintScreen", [KEY_SCROLL_LOCK] = "ScrollLock",
    [KEY_PAUSE] = "Pause", [KEY_INSERT] = "Insert", [KEY_HOME] = "Home",
    [KEY_PAGE_UP] = "PageUp", [KEY_DELETE] = "Delete", [KEY_END] = "End",
    [KEY_PAGE_DOWN] = "PageDown", [KEY_RIGHT] = "Right", [KEY_LEFT] = "Left",
    [KEY_DOWN] = "Down", [KEY_UP] = "Up", [KEY_NUM_LOCK] = "NumLock",
    [KEY_KP_SLASH] = "Keypad/", [KEY_KP_STAR] = "Keypad*",
    [KEY_KP_MINUS] = "Keypad-", [KEY_KP_PLUS] = "Keypad+",
    [KEY_KP_ENTER] = "KeypadEnter",
    [KEY_KP_1] = "Keypad1", [KEY_KP_2] = "Keypad2", [KEY_KP_3] = "Keypad3",
    [KEY_KP_4] = "Keypad4", [KEY_KP_5] = "Keypad5", [KEY_KP_6] = "Keypad6",
    [KEY_KP_7] = "Keypad7", [KEY_KP_8] = "Keypad8", [KEY_KP_9] = "Keypad9",
    [KEY_KP_0] = "Keypad0", [KEY_KP_PERIOD] = "Keypad.", [KEY_MENU] = "Menu",
    [KEY_LEFT_CTRL] = "LeftCtrl", [KEY_LEFT_SHIFT] = "LeftShift",
    [KEY_LEFT_ALT] = "LeftAlt", [KEY_LEFT_SUPER] = "LeftWindows",
    [KEY_RIGHT_CTRL] = "RightCtrl", [KEY_RIGHT_SHIFT] = "RightShift",
    [KEY_RIGHT_ALT] = "RightAlt", [KEY_RIGHT_SUPER] = "RightWindows",
    /* the media keys (K541) */
    [KEY_MEDIA_PLAY_PAUSE] = "PlayPause", [KEY_MEDIA_NEXT] = "NextTrack",
    [KEY_MEDIA_PREVIOUS] = "PreviousTrack", [KEY_MEDIA_STOP] = "Stop",
    [KEY_VOLUME_MUTE] = "Mute", [KEY_VOLUME_UP] = "VolumeUp", [KEY_VOLUME_DOWN] = "VolumeDown",
};

const char *key_name(uint16_t key)
{
    if (key < KEY_CODE_END && names[key] != 0)
        return names[key];
    return "?";
}

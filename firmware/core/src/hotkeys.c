/* Global hotkey table (see hotkeys.h). Change it here and regenerate the sticker. */
#include "comp/hotkeys.h"
#include "comp/keys.h"
#include "comp/util.h"

const hotkey_t hotkeys[] = {
    {KEY_FN | KEY_ESC, HK_APP, "menu", "Menu"},
    {KEY_FN | KEY_F1, HK_APP, "help", "Help"},
    {KEY_FN | KEY_F2, HK_APP, "write", "Write"},
    {KEY_FN | KEY_F3, HK_APP, "files", "Files"},
    {KEY_FN | KEY_F4, HK_APP, "todo", "To-do"},
    {KEY_FN | KEY_F5, HK_APP, "cal", "Calendar"},
    {KEY_FN | KEY_F6, HK_APP, "mail", "Mail"},
    {KEY_FN | KEY_F7, HK_APP, "chat", "Chat"},
    {KEY_FN | KEY_F8, HK_APP, "calc", "Calc / BASIC"},
    {KEY_FN | KEY_F9, HK_APP, "sheet", "Sheet"},
    {KEY_FN | KEY_F10, HK_APP, "settings", "Settings"},
    {KEY_FN | KEY_F11, HK_SCHEME, 0, "Amber/Green/Paper"},
    {KEY_FN | KEY_F12, HK_STANDBY, 0, "Screen off"},
};
const int hotkey_count = COUNT(hotkeys);

const convention_t key_conventions[] = {
    {"Arrows", "Move / choose"},
    {"Enter", "Open / OK"},
    {"Esc", "Back / Cancel"},
    {"F1", "Help in every app"},
    {"Ctrl+S", "Save"},
    {"Ctrl+P", "Print"},
    {"Ctrl+F", "Find"},
    {"Fn+Arrows", "Home End PgUp PgDn"},
    {"Fn+/", "\\   (Fn+Shift+/ = |)"},
    {"Fn+Bksp", "Insert"},
    {"Power", "Standby; hold 1 s from off = on, 10 s = restart"},
};
const int key_convention_count = COUNT(key_conventions);

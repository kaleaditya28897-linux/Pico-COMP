/* Launcher (the Model 100's main menu) and the Help screen. */
#include <stdio.h>
#include <string.h>

#include "comp/app.h"
#include "comp/hotkeys.h"
#include "comp/keys.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

/* ---------------- launcher ---------------- */

#define COLS 4
static int sel;
static const app_t *shown[48];
static int nshown;

static void collect(void)
{
    nshown = 0;
    for (int i = 0; i < app_count && nshown < COUNT(shown); i++)
        if (strcmp(app_list[i]->id, "menu"))
            shown[nshown++] = app_list[i];
}

static const char *hotkey_for(const char *id)
{
    for (int i = 0; i < hotkey_count; i++)
        if (hotkeys[i].action == HK_APP && !strcmp(hotkeys[i].arg, id))
            return key_name(hotkeys[i].key);
    return "";
}

static void menu_enter(const char *arg)
{
    (void)arg;
    collect();
    if (sel >= nshown)
        sel = 0;
}

static void menu_draw(void)
{
    int top = term_app_top() + 1;
    int cw = TERM_COLS / COLS;
    ui_center(top, A_BRIGHT, "P I C O - C O M P");
    char line[80];
    time_t now = local_now();
    if (now > 86400) {
        int y, mo, d, h, mi, wd;
        date_split(now, &y, &mo, &d, &h, &mi, NULL, &wd);
        snprintf(line, sizeof line, "%s %d %s %d   %02d:%02d", day_name(wd), d, month_name(mo), y, h, mi);
    } else
        str_copy(line, "Clock not set: Settings > Date and time, or join Wi-Fi", sizeof line);
    ui_center(top + 1, A_DIM, line);

    int rows = (nshown + COLS - 1) / COLS;
    int y0 = top + 3;
    for (int i = 0; i < nshown; i++) {
        int c = i % COLS, r = i / COLS;
        int x = c * cw + 1;
        int y = y0 + r * 2;
        if (y > term_app_bottom() - 2)
            break;
        uint8_t a = i == sel ? A_SELECT : A_NORMAL;
        term_fill(x, y, cw - 2, 1, ' ', a);
        term_putsn(x + 1, y, a, shown[i]->title, cw - 4);
    }
    (void)rows;
    if (sel >= 0 && sel < nshown) {
        int y = term_app_bottom() - 1;
        const char *hk = hotkey_for(shown[sel]->id);
        snprintf(line, sizeof line, "%s%s%s", shown[sel]->blurb ? shown[sel]->blurb : "", *hk ? "   " : "", hk);
        ui_center(y, A_DIM, line);
    }
    app_footer("Arrows Choose|Enter Open|F1 Help|Fn+F10 Settings");
}

static void menu_key(int key)
{
    int n = nshown;
    switch (key) {
    case KEY_LEFT: if (sel > 0) sel--; break;
    case KEY_RIGHT: if (sel < n - 1) sel++; break;
    case KEY_UP: if (sel >= COLS) sel -= COLS; break;
    case KEY_DOWN: if (sel + COLS < n) sel += COLS; break;
    case KEY_HOME: sel = 0; break;
    case KEY_END: sel = n - 1; break;
    case KEY_ENTER:
        if (sel >= 0 && sel < n)
            app_open(shown[sel]->id, NULL);
        return;
    case KEY_F1: app_open("help", NULL); return;
    default:
        /* first letter jumps to the next app starting with it */
        if (KEY_IS_CHAR(key)) {
            for (int k = 1; k <= n; k++) {
                int i = (sel + k) % n;
                char a = shown[i]->title[0], b = (char)key;
                if ((a | 32) == (b | 32)) {
                    sel = i;
                    break;
                }
            }
        }
        break;
    }
    app_redraw();
}

const app_t app_menu = {
    .id = "menu", .title = "Menu", .blurb = "All programs",
    .enter = menu_enter, .key = menu_key, .draw = menu_draw,
};

/* ---------------- help ---------------- */

static int help_scroll;

static void help_draw(void)
{
    int y = term_app_top() + 1 - help_scroll;
    int x2 = TERM_COLS / 2 + 1;
    term_puts(2, y, A_BRIGHT, "Global hotkeys (any program)");
    term_puts(x2, y, A_BRIGHT, "In every program");
    int r = 0;
    for (int i = 0; i < hotkey_count; i++, r++)
        term_printf(2, y + 2 + r, A_NORMAL, "%-12s %s", key_name(hotkeys[i].key), hotkeys[i].label);
    for (int i = 0; i < key_convention_count; i++)
        term_printf(x2, y + 2 + i, A_NORMAL, "%-10s %s", key_conventions[i].keys, key_conventions[i].meaning);
    int y2 = y + 3 + (r > key_convention_count ? r : key_convention_count);
    term_puts(2, y2, A_BRIGHT, "Programs");
    for (int i = 0; i < app_count; i++)
        term_printf(2, y2 + 1 + i, A_NORMAL, "%-14s %s", app_list[i]->title, app_list[i]->blurb ? app_list[i]->blurb : "");
    app_footer("Esc Back|Up/Down Scroll");
}

static void help_key(int key)
{
    if (key == KEY_ESC || key == KEY_F1)
        app_back();
    else if (key == KEY_DOWN || key == KEY_PGDN)
        help_scroll += key == KEY_DOWN ? 1 : 10;
    else if (key == KEY_UP || key == KEY_PGUP)
        help_scroll -= key == KEY_UP ? 1 : 10;
    if (help_scroll < 0)
        help_scroll = 0;
    app_redraw();
}

static void help_enter(const char *arg)
{
    (void)arg;
    help_scroll = 0;
}

const app_t app_help = {
    .id = "help", .title = "Help", .blurb = "Hotkeys and programs",
    .enter = help_enter, .key = help_key, .draw = help_draw,
};

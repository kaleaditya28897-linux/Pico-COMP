/* Write: the text editor (documents in /emmc/docs, any file by path). */
#include <stdio.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/mem.h"
#include "comp/services.h"
#include "comp/tedit.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define WRITE_MAX (176 * 1024)

typedef struct {
    tedit_t te;
    char mem[WRITE_MAX];
} wstate_t;
static wstate_t *W;
_Static_assert(sizeof(wstate_t) <= APP_ARENA, "must fit the app arena");                   /* in the app arena while Write is in front */
#define te (W->te)
static size_t saved_cur;              /* cursor, restored when the same document comes back */
static char path[VFS_PATH_MAX];       /* "" = untitled */
static char find_text[128];
static bool loaded;

static const char *docs(void) { return vfs_app_dir("docs"); }

static bool load(const char *p)
{
    long n = te_load(&te, p);
    if (n < 0) {
        te_set_text(&te, "", 0);
        str_copy(path, p, sizeof path);          /* new file: created on first save */
        loaded = true;
        return true;
    }
    str_copy(path, p, sizeof path);
    loaded = true;
    if (n >= (long)WRITE_MAX - 1) {
        te.readonly = true;
        app_status("File too large: opened read-only");
    } else
        te.readonly = false;
    cfg_set("write_last", path);
    return true;
}

static bool save_to(const char *p)
{
    const char *text = te_text(&te);
    if (vfs_write_all(p, text, te_len(&te)) != 0) {
        ui_message("Could not save the file. Is the card full or missing?");
        return false;
    }
    str_copy(path, p, sizeof path);
    te.modified = false;
    cfg_set("write_last", path);
    return true;
}

static void autosave(void)
{
    if (!loaded || !te.modified || te.readonly)
        return;
    if (!path[0]) {                              /* untitled: never lose it */
        char name[64], d[16], t[8];
        time_t now = local_now();
        fmt_date(d, sizeof d, now);
        fmt_time(t, sizeof t, now);
        t[2] = t[3];
        t[3] = t[4];
        t[4] = 0;
        snprintf(name, sizeof name, "untitled-%s-%s.txt", d, t);
        char p[VFS_PATH_MAX];
        vfs_join(p, sizeof p, docs(), name);
        save_to(p);
        return;
    }
    save_to(path);
}

static void open_cb(const char *p, void *ctx)
{
    (void)ctx;
    if (!p)
        return;
    autosave();
    load(p);
    app_redraw();
}

static void saveas_cb(const char *name, void *ctx)
{
    (void)ctx;
    if (!name || !*name)
        return;
    char p[VFS_PATH_MAX];
    if (name[0] == '/')
        str_copy(p, name, sizeof p);
    else {
        char n[64];
        str_copy(n, name, sizeof n);
        if (!strchr(n, '.'))
            str_cat(n, ".txt", sizeof n);
        vfs_join(p, sizeof p, docs(), n);
    }
    if (save_to(p))
        app_status("Saved");
    app_redraw();
}

static void find_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (!s || !*s)
        return;
    str_copy(find_text, s, sizeof find_text);
    if (!te_find(&te, find_text, false))
        app_status("Not found");
    app_redraw();
}

static char replace_from[128];
static void replace_with_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (!s)
        return;
    int n = te_replace_all(&te, replace_from, s);
    char msg[48];
    snprintf(msg, sizeof msg, "%d replaced", n);
    app_status(msg);
    app_redraw();
}

static void replace_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (!s || !*s)
        return;
    str_copy(replace_from, s, sizeof replace_from);
    ui_prompt("Replace with", "", replace_with_cb, NULL);
}

static void goto_cb(const char *s, void *ctx)
{
    (void)ctx;
    int n;
    if (s && sscanf(s, "%d", &n) == 1 && n > 0)
        te_goto_line(&te, n);
    app_redraw();
}

static void new_doc(void)
{
    autosave();
    te_set_text(&te, "", 0);
    te.readonly = false;
    path[0] = 0;
    loaded = true;
    app_redraw();
}

static const char *const help_text =
    "Ctrl+S Save        F2 Save as       Ctrl+O Open      Ctrl+N New\n"
    "Ctrl+P Print       Ctrl+F Find      F3 Find next     Ctrl+R Replace all\n"
    "Ctrl+G Go to line  F6 Wrap on/off   Ins Overwrite    Ctrl+Z Undo\n"
    "Shift+arrows Select   Ctrl+A All   Ctrl+C Copy   Ctrl+X Cut   Ctrl+V Paste\n"
    "Ctrl+K Cut to end of line   Ctrl+Left/Right Word   Ctrl+Home/End Top/bottom\n"
    "Esc Back (saves automatically)";

static void write_enter(const char *arg)
{
    W = app_mem(sizeof *W);
    te_init(&te, W->mem, WRITE_MAX);
    loaded = false;
    if (arg && *arg) {
        if (strcmp(arg, path))
            saved_cur = 0;
        load(arg);
    } else if (path[0]) {
        load(path);                              /* back to the document we left */
    } else {
        const char *last = cfg_get("write_last", "");
        vfs_entry_t e;
        if (*last && vfs_stat(last, &e) == 0)
            load(last);
        else
            new_doc();
        saved_cur = 0;
    }
    if (saved_cur <= te_len(&te))
        te_goto(&te, saved_cur);
}

static void write_leave(void)
{
    autosave();
    saved_cur = te.cur;
    cfg_save();
}

static void write_draw(void)
{
    int top = term_app_top(), bottom = term_app_bottom();
    te_draw(&te, 0, top, TERM_COLS, bottom - top, true);
    int line, col;
    te_line_col(&te, &line, &col);
    char info[TERM_COLS + 1];
    snprintf(info, sizeof info, " %s%s%s", path[0] ? vfs_basename(path) : "(untitled)", te.modified ? " *" : "",
             te.readonly ? " [read-only]" : "");
    term_fill(0, bottom, TERM_COLS, 1, ' ', A_INVERSE);
    term_puts(0, bottom, A_INVERSE, info);
    char right[64];
    snprintf(right, sizeof right, "Ln %d Col %d  %d words  %s%s ", line, col, te_words(&te),
             te.overwrite ? "OVR" : "INS", te.wrap ? "" : " NOWRAP");
    term_puts(TERM_COLS - (int)strlen(right), bottom, A_INVERSE, right);
    app_footer("F1 Help|^S Save|^O Open|^N New|^P Print|^F Find|Esc Back");
}

static void write_key(int key)
{
    switch (key) {
    case KEY_ESC:
        app_back();
        return;
    case KEY_F1:
        ui_message(help_text);
        return;
    case KEY_CTRL_('s'):
        if (path[0]) {
            if (save_to(path))
                app_status("Saved");
        } else
            ui_prompt("Save as (name)", "", saveas_cb, NULL);
        break;
    case KEY_F2:
        ui_prompt("Save as (name)", path[0] ? vfs_basename(path) : "", saveas_cb, NULL);
        break;
    case KEY_CTRL_('o'):
        ui_pick_file("Open", docs(), NULL, true, open_cb, NULL);
        break;
    case KEY_CTRL_('n'):
        new_doc();
        break;
    case KEY_CTRL_('p'): {
        const char *text = te_text(&te);
        int pages = print_text(path[0] ? path : "untitled", text, te_len(&te));
        char msg[64];
        if (pages < 0)
            snprintf(msg, sizeof msg, "Printer not ready (%s)", print_destination());
        else
            snprintf(msg, sizeof msg, "Printed %d page%s", pages, pages == 1 ? "" : "s");
        app_status(msg);
        break;
    }
    case KEY_CTRL_('f'):
        ui_prompt("Find", find_text, find_cb, NULL);
        break;
    case KEY_F3:
        if (find_text[0] && !te_find(&te, find_text, false))
            app_status("Not found");
        break;
    case KEY_CTRL_('r'):
        ui_prompt("Replace (all)", find_text, replace_cb, NULL);
        break;
    case KEY_CTRL_('g'):
        ui_prompt("Go to line", "", goto_cb, NULL);
        break;
    case KEY_F6:
        te.wrap = !te.wrap;
        te.hscroll = 0;
        te.top = 0;
        break;
    default:
        if (!te_key(&te, key))
            return;
        break;
    }
    app_redraw();
}

static void write_save(void) { autosave(); }

const app_t app_write = {
    .id = "write", .title = "Write", .blurb = "Text editor: letters, notes, code",
    .enter = write_enter, .leave = write_leave, .key = write_key, .draw = write_draw, .save = write_save,
};

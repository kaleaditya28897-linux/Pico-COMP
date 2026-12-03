/* Widgets and modal dialogs (see ui.h). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

/* ---------------- list ---------------- */

void list_fix(ui_list_t *l)
{
    if (l->count <= 0) {
        l->sel = -1;
        l->top = 0;
        return;
    }
    if (l->sel < 0)
        l->sel = 0;
    if (l->sel >= l->count)
        l->sel = l->count - 1;
    int rows = l->rows > 0 ? l->rows : 1;
    if (l->sel < l->top)
        l->top = l->sel;
    if (l->sel >= l->top + rows)
        l->top = l->sel - rows + 1;
    if (l->top > l->count - rows)
        l->top = l->count - rows;
    if (l->top < 0)
        l->top = 0;
}

bool list_key(ui_list_t *l, int key)
{
    int page = l->rows > 1 ? l->rows - 1 : 1;
    switch (key) {
    case KEY_UP: l->sel--; break;
    case KEY_DOWN: l->sel++; break;
    case KEY_PGUP: l->sel -= page; break;
    case KEY_PGDN: l->sel += page; break;
    case KEY_HOME: l->sel = 0; break;
    case KEY_END: l->sel = l->count - 1; break;
    default: return false;
    }
    list_fix(l);
    return true;
}

void list_draw(ui_list_t *l, int x, int y, int w, int h,
               void (*item)(int i, char *out, int n, uint8_t *attr, void *ctx), void *ctx)
{
    l->rows = h;
    list_fix(l);
    char buf[TERM_COLS + 1];
    for (int r = 0; r < h; r++) {
        int i = l->top + r;
        term_fill(x, y + r, w, 1, ' ', A_NORMAL);
        if (i >= l->count)
            continue;
        uint8_t attr = i == l->sel ? A_SELECT : A_NORMAL;
        buf[0] = 0;
        item(i, buf, (int)sizeof buf, &attr, ctx);
        term_fill(x, y + r, w, 1, ' ', attr);
        term_putsn(x + 1, y + r, attr, buf, w - 2);
    }
    /* scroll marks */
    if (l->top > 0)
        term_put(x + w - 1, y, 0x18, A_DIM);
    if (l->top + h < l->count)
        term_put(x + w - 1, y + h - 1, 0x19, A_DIM);
}

/* ---------------- one-line input ---------------- */

void input_set(ui_input_t *in, const char *text)
{
    int max = in->max > 0 && in->max < (int)sizeof in->buf ? in->max : (int)sizeof in->buf - 1;
    str_copy(in->buf, text ? text : "", (size_t)max + 1);
    in->len = (int)strlen(in->buf);
    in->cur = in->len;
    in->scroll = 0;
}

bool input_key(ui_input_t *in, int key)
{
    int max = in->max > 0 && in->max < (int)sizeof in->buf ? in->max : (int)sizeof in->buf - 1;
    switch (key) {
    case KEY_LEFT: if (in->cur > 0) in->cur--; return true;
    case KEY_RIGHT: if (in->cur < in->len) in->cur++; return true;
    case KEY_HOME: in->cur = 0; return true;
    case KEY_END: in->cur = in->len; return true;
    case KEY_BACKSPACE:
        if (in->cur > 0) {
            memmove(in->buf + in->cur - 1, in->buf + in->cur, (size_t)(in->len - in->cur + 1));
            in->cur--;
            in->len--;
        }
        return true;
    case KEY_DELETE:
        if (in->cur < in->len) {
            memmove(in->buf + in->cur, in->buf + in->cur + 1, (size_t)(in->len - in->cur));
            in->len--;
        }
        return true;
    case KEY_CTRL_('u'):
        in->len = in->cur = 0;
        in->buf[0] = 0;
        return true;
    }
    if (KEY_IS_CHAR(key) && in->len < max) {
        memmove(in->buf + in->cur + 1, in->buf + in->cur, (size_t)(in->len - in->cur + 1));
        in->buf[in->cur++] = (char)key;
        in->len++;
        return true;
    }
    return false;
}

void input_draw(ui_input_t *in, int x, int y, int w, uint8_t attr, bool focus)
{
    if (in->cur < in->scroll)
        in->scroll = in->cur;
    if (in->cur >= in->scroll + w)
        in->scroll = in->cur - w + 1;
    term_fill(x, y, w, 1, ' ', attr);
    for (int i = 0; i < w && in->scroll + i < in->len; i++)
        term_put(x + i, y, in->password ? '*' : (uint8_t)in->buf[in->scroll + i], attr);
    if (focus)
        term_cursor(x + in->cur - in->scroll, y);
}

/* ---------------- dialogs ---------------- */

typedef enum { DLG_PROMPT, DLG_CONFIRM, DLG_MESSAGE, DLG_CHOOSE, DLG_FILES } dlg_kind_t;

#define FILES_MAX 128

typedef struct {
    char name[48];
    bool dir;
} fentry_t;

typedef struct {
    dlg_kind_t kind;
    char title[64];
    char text[512];
    ui_input_t in;
    ui_list_t list;
    const char *const *items;
    ui_text_cb text_cb;
    ui_bool_cb bool_cb;
    ui_index_cb index_cb;
    void *ctx;
    /* file chooser */
    char dir[VFS_PATH_MAX];
    char ext[12];
    bool allow_new;
    int nfiles;
} dialog_t;

/* one list for the file chooser in front (a chooser opened over another takes it over; the lower one
 * reads its folder again when it is back on top) */
static fentry_t files[FILES_MAX];
static const dialog_t *files_owner;

#define DLG_STACK 3
static dialog_t dlg[DLG_STACK];
static int ndlg;

static dialog_t *push(dlg_kind_t kind, const char *title)
{
    if (ndlg == DLG_STACK)
        return NULL;
    dialog_t *d = &dlg[ndlg++];
    memset(d, 0, sizeof *d);
    d->kind = kind;
    str_copy(d->title, title ? title : "", sizeof d->title);
    app_redraw();
    return d;
}

static void pop(void)
{
    if (ndlg && files_owner == &dlg[ndlg - 1])
        files_owner = NULL;
    if (ndlg)
        ndlg--;
    term_cursor(-1, -1);
    app_redraw();
}

bool ui_dialog_active(void) { return ndlg > 0; }
void ui_dialog_reset(void) { ndlg = 0; }

void ui_prompt(const char *title, const char *initial, ui_text_cb cb, void *ctx)
{
    dialog_t *d = push(DLG_PROMPT, title);
    if (!d)
        return;
    input_set(&d->in, initial);
    d->text_cb = cb;
    d->ctx = ctx;
}

void ui_password(const char *title, ui_text_cb cb, void *ctx)
{
    ui_prompt(title, "", cb, ctx);
    if (ndlg)
        dlg[ndlg - 1].in.password = true;
}

void ui_confirm(const char *question, ui_bool_cb cb, void *ctx)
{
    dialog_t *d = push(DLG_CONFIRM, "Confirm");
    if (!d)
        return;
    str_copy(d->text, question, sizeof d->text);
    d->bool_cb = cb;
    d->ctx = ctx;
}

void ui_message(const char *text)
{
    dialog_t *d = push(DLG_MESSAGE, "");
    if (d)
        str_copy(d->text, text, sizeof d->text);
}

void ui_choose(const char *title, const char *const *items, int n, int sel, ui_index_cb cb, void *ctx)
{
    dialog_t *d = push(DLG_CHOOSE, title);
    if (!d)
        return;
    d->items = items;
    d->list.count = n;
    d->list.sel = sel;
    d->index_cb = cb;
    d->ctx = ctx;
}

static int file_cmp(const void *a, const void *b)
{
    const fentry_t *fa = a, *fb = b;
    if (fa->dir != fb->dir)
        return fa->dir ? -1 : 1;        /* folders first */
    return strcmp(fa->name, fb->name);
}

static void add_file(const vfs_entry_t *e, void *ctx)
{
    dialog_t *d = ctx;
    if (d->nfiles >= FILES_MAX || e->name[0] == '.')
        return;
    if (!e->dir && d->ext[0] && !str_ends(e->name, d->ext))
        return;
    if (!e->dir && str_ends(e->name, ".new"))
        return;
    str_copy(files[d->nfiles].name, e->name, sizeof files[0].name);
    files[d->nfiles].dir = e->dir;
    d->nfiles++;
}

static void files_load(dialog_t *d)
{
    files_owner = d;
    d->nfiles = 0;
    if (strchr(d->dir + 1, '/')) {          /* a parent entry, except at a volume root */
        str_copy(files[0].name, "..", sizeof files[0].name);
        files[0].dir = true;
        d->nfiles = 1;
    }
    int first = d->nfiles;
    vfs_list(d->dir, add_file, d);
    qsort(files + first, (size_t)(d->nfiles - first), sizeof files[0], file_cmp);
    d->list.count = d->nfiles + (d->allow_new ? 1 : 0);
    d->list.sel = 0;
    d->list.top = 0;
}

/* the shared list holds d's folder (read again, keeping the place, if another chooser used it) */
static void files_claim(dialog_t *d)
{
    if (files_owner == d)
        return;
    int sel = d->list.sel, top = d->list.top;
    files_load(d);
    d->list.sel = sel;
    d->list.top = top;
    list_fix(&d->list);
}

void ui_pick_file(const char *title, const char *dir, const char *ext, bool allow_new, ui_text_cb cb, void *ctx)
{
    dialog_t *d = push(DLG_FILES, title);
    if (!d)
        return;
    str_copy(d->dir, dir, sizeof d->dir);
    str_copy(d->ext, ext ? ext : "", sizeof d->ext);
    d->allow_new = allow_new;
    d->text_cb = cb;
    d->ctx = ctx;
    vfs_mkdirs(dir);
    files_load(d);
}

static void new_file_named(const char *name, void *ctx)
{
    dialog_t *d = ctx;     /* the file chooser under this prompt */
    if (!name || !*name)
        return;
    char fname[64];
    str_copy(fname, name, sizeof fname);
    for (char *p = fname; *p; p++)
        *p = (char)tolower((unsigned char)*p);
    if (d->ext[0] && !str_ends(fname, d->ext))
        str_cat(fname, d->ext, sizeof fname);
    char path[VFS_PATH_MAX];
    vfs_join(path, sizeof path, d->dir, fname);
    ui_text_cb cb = d->text_cb;
    void *cctx = d->ctx;
    ndlg = (int)(d - dlg);          /* close the prompt (already popped) and the chooser */
    app_redraw();
    cb(path, cctx);
}

bool ui_dialog_key(int key)
{
    if (!ndlg)
        return false;
    dialog_t *d = &dlg[ndlg - 1];
    switch (d->kind) {
    case DLG_MESSAGE:
        pop();
        return true;
    case DLG_CONFIRM: {
        int k = KEY_BASE(key);
        if (k == 'y' || k == 'Y' || k == KEY_ENTER || k == 'n' || k == 'N' || k == KEY_ESC) {
            bool yes = k == 'y' || k == 'Y' || k == KEY_ENTER;
            ui_bool_cb cb = d->bool_cb;
            void *ctx = d->ctx;
            pop();
            if (cb)
                cb(yes, ctx);
        }
        return true;
    }
    case DLG_PROMPT:
        if (key == KEY_ENTER || key == KEY_ESC) {
            char text[256];
            str_copy(text, d->in.buf, sizeof text);
            ui_text_cb cb = d->text_cb;
            void *ctx = d->ctx;
            pop();
            if (cb)
                cb(key == KEY_ENTER ? text : NULL, ctx);
        } else
            input_key(&d->in, key);
        return true;
    case DLG_CHOOSE:
        if (key == KEY_ENTER || key == KEY_ESC) {
            int sel = key == KEY_ENTER ? d->list.sel : -1;
            ui_index_cb cb = d->index_cb;
            void *ctx = d->ctx;
            pop();
            if (cb)
                cb(sel, ctx);
        } else
            list_key(&d->list, key);
        return true;
    case DLG_FILES:
        files_claim(d);
        if (key == KEY_ESC) {
            ui_text_cb cb = d->text_cb;
            void *ctx = d->ctx;
            pop();
            if (cb)
                cb(NULL, ctx);
        } else if (key == KEY_ENTER && d->list.sel >= 0) {
            if (d->list.sel == d->nfiles) {             /* "New file..." */
                ui_prompt("New file name", "", new_file_named, d);
                return true;
            }
            const char *n = files[d->list.sel].name;
            if (!strcmp(n, "..")) {
                char *s = strrchr(d->dir, '/');
                if (s && s != d->dir)
                    *s = 0;
                files_load(d);
            } else if (files[d->list.sel].dir) {
                char p[VFS_PATH_MAX];
                vfs_join(p, sizeof p, d->dir, n);
                str_copy(d->dir, p, sizeof d->dir);
                files_load(d);
            } else {
                char path[VFS_PATH_MAX];
                vfs_join(path, sizeof path, d->dir, n);
                ui_text_cb cb = d->text_cb;
                void *ctx = d->ctx;
                pop();
                if (cb)
                    cb(path, ctx);
            }
        } else
            list_key(&d->list, key);
        return true;
    }
    return true;
}

static void choose_item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)attr;
    dialog_t *d = ctx;
    str_copy(out, d->items[i], (size_t)n);
}

static void file_item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    dialog_t *d = ctx;
    if (i == d->nfiles) {
        str_copy(out, "+ New file...", (size_t)n);
        if (*attr == A_NORMAL)
            *attr = A_BRIGHT;
        return;
    }
    if (files_owner != d) {                 /* under another chooser: just the frame */
        out[0] = 0;
        return;
    }
    snprintf(out, (size_t)n, "%s%s", files[i].name, files[i].dir ? "/" : "");
}

void ui_dialog_draw(void)
{
    for (int k = 0; k < ndlg; k++) {
        dialog_t *d = &dlg[k];
        int rows = term_rows();
        bool top = k == ndlg - 1;
        switch (d->kind) {
        case DLG_PROMPT: {
            int w = 60, x = (TERM_COLS - w) / 2, y = rows / 2 - 2;
            term_box(x, y, w, 4, A_BRIGHT, d->title);
            input_draw(&d->in, x + 2, y + 1, w - 4, A_INVERSE, top);
            term_puts(x + 2, y + 2, A_DIM, "Enter OK   Esc Cancel");
            break;
        }
        case DLG_CONFIRM:
        case DLG_MESSAGE: {
            int w = 60, x = (TERM_COLS - w) / 2;
            int lines = ui_wrap_lines(d->text, w - 4);
            if (lines > rows - 6)
                lines = rows - 6;
            int h = lines + 4, y = (rows - h) / 2;
            term_box(x, y, w, h, A_BRIGHT, d->kind == DLG_CONFIRM ? "Confirm" : d->title);
            ui_wrap(x + 2, y + 1, w - 4, lines, A_BRIGHT, d->text);
            term_puts(x + 2, y + h - 2, A_DIM, d->kind == DLG_CONFIRM ? "Y / Enter = Yes    N / Esc = No" : "Any key");
            if (top)
                term_cursor(-1, -1);
            break;
        }
        case DLG_CHOOSE:
        case DLG_FILES: {
            int w = 56, h = rows - 6, x = (TERM_COLS - w) / 2, y = 3;
            char title[96];
            if (d->kind == DLG_FILES)
                snprintf(title, sizeof title, "%s: %s", d->title, d->dir);
            else
                str_copy(title, d->title, sizeof title);
            term_box(x, y, w, h, A_BRIGHT, title);
            if (d->kind == DLG_FILES && top)
                files_claim(d);
            list_draw(&d->list, x + 1, y + 1, w - 2, h - 2, d->kind == DLG_FILES ? file_item : choose_item, d);
            if (top)
                term_cursor(-1, -1);
            break;
        }
        }
    }
}

/* ---------------- text helpers ---------------- */

void ui_center(int y, uint8_t attr, const char *s)
{
    int n = (int)strlen(s);
    term_puts((TERM_COLS - n) / 2 < 0 ? 0 : (TERM_COLS - n) / 2, y, attr, s);
}

/* walks the paragraph, calling emit for each wrapped line; returns lines */
static int wrap(const char *t, int w, int x, int y, int maxh, uint8_t attr, bool draw)
{
    int line = 0;
    while (*t) {
        if (*t == '\n') {
            t++;
            line++;
            continue;
        }
        int n = 0, cut = -1;
        while (t[n] && t[n] != '\n' && n < w) {
            if (t[n] == ' ')
                cut = n;
            n++;
        }
        if (t[n] && t[n] != '\n' && t[n] != ' ' && cut > 0)
            n = cut;
        if (draw && line < maxh)
            term_putsn(x, y + line, attr, t, n);
        t += n;
        while (*t == ' ')
            t++;
        if (*t == '\n')
            t++;
        line++;
    }
    return line;
}

void ui_wrap(int x, int y, int w, int h, uint8_t attr, const char *text) { wrap(text, w, x, y, h, attr, true); }
int ui_wrap_lines(const char *text, int w) { return wrap(text, w, 0, 0, 0, 0, false); }

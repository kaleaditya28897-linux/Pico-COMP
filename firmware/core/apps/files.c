/* Files: browse the eMMC and the SD card, open, copy, move, rename, delete, print. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/mem.h"
#include "comp/services.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define MAXF 400

typedef struct {
    char name[64];
    uint32_t size;
    time_t mtime;
    bool dir;
} fent_t;

#define PRINT_MAX (128 * 1024)
static fent_t *ents;                 /* in the app arena: MAXF entries */
static char *pbuf;                   /* in the app arena: a file being printed */
static int nents;
static ui_list_t list;
static char cwd[VFS_PATH_MAX] = HOME;
static char mark[VFS_PATH_MAX];      /* file chosen for copy / move */
static bool mark_move;

static int cmp(const void *a, const void *b)
{
    const fent_t *x = a, *y = b;
    if (x->dir != y->dir)
        return x->dir ? -1 : 1;
    return strcmp(x->name, y->name);
}

static void add(const vfs_entry_t *e, void *ctx)
{
    (void)ctx;
    if (nents >= MAXF || str_ends(e->name, ".new"))
        return;
    str_copy(ents[nents].name, e->name, sizeof ents[0].name);
    ents[nents].size = e->size;
    ents[nents].mtime = e->mtime;
    ents[nents].dir = e->dir;
    nents++;
}

static void reload(void)
{
    nents = 0;
    if (strchr(cwd + 1, '/')) {
        str_copy(ents[0].name, "..", sizeof ents[0].name);
        ents[0].dir = true;
        nents = 1;
    }
    int first = nents;
    if (vfs_list(cwd, add, NULL) < 0 && !strcmp(cwd, "/sd"))
        app_status("No SD card");
    qsort(ents + first, (size_t)(nents - first), sizeof ents[0], cmp);
    list.count = nents;
    list_fix(&list);
    app_redraw();
}

static void sel_path(char *out, size_t n)
{
    vfs_join(out, n, cwd, list.sel >= 0 ? ents[list.sel].name : "");
}

/* which app opens a file */
static const char *app_for(const char *name)
{
    static const struct {
        const char *ext, *app;
    } map[] = {{".csv", "sheet"}, {".sht", "sheet"}, {".bas", "calc"}, {".db", "db"}, {".vcf", "db"},
               {".eml", "mail"}, {".gmi", "web"}};
    for (int i = 0; i < COUNT(map); i++)
        if (str_ends(name, map[i].ext) && app_find(map[i].app))
            return map[i].app;
    return "write";
}

static void open_sel(void)
{
    if (list.sel < 0)
        return;
    fent_t *e = &ents[list.sel];
    if (!strcmp(e->name, "..")) {
        char *s = strrchr(cwd, '/');
        if (s && s != cwd)
            *s = 0;
        list.sel = 0;
        reload();
    } else if (e->dir) {
        char p[VFS_PATH_MAX];
        sel_path(p, sizeof p);
        str_copy(cwd, p, sizeof cwd);
        list.sel = 0;
        list.top = 0;
        reload();
    } else {
        char p[VFS_PATH_MAX];
        sel_path(p, sizeof p);
        app_open(app_for(e->name), p);
    }
}

static int copy_file(const char *from, const char *to)
{
    vfile_t *a = vf_open(from, "r");
    if (!a)
        return -1;
    vfile_t *b = vf_open(to, "w");
    if (!b) {
        vf_close(a);
        return -1;
    }
    size_t cap;
    char *buf = scratch(&cap);
    int n, ok = 0;
    while ((n = vf_read(a, buf, cap)) > 0)
        if (vf_write(b, buf, (size_t)n) != n) {
            ok = -1;
            break;
        }
    vf_close(a);
    if (vf_close(b))
        ok = -1;
    return ok;
}

static void rename_cb(const char *name, void *ctx)
{
    (void)ctx;
    if (!name || !*name || strchr(name, '/'))
        return;
    char from[VFS_PATH_MAX], to[VFS_PATH_MAX];
    sel_path(from, sizeof from);
    vfs_join(to, sizeof to, cwd, name);
    if (vfs_rename(from, to))
        ui_message("Could not rename.");
    reload();
}

static void mkdir_cb(const char *name, void *ctx)
{
    (void)ctx;
    if (!name || !*name || strchr(name, '/'))
        return;
    char p[VFS_PATH_MAX];
    vfs_join(p, sizeof p, cwd, name);
    if (vfs_mkdir(p))
        ui_message("Could not create the folder.");
    reload();
}

static void delete_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (!yes)
        return;
    char p[VFS_PATH_MAX];
    sel_path(p, sizeof p);
    if (vfs_remove(p))
        ui_message("Could not delete (folders must be empty).");
    reload();
}

static void paste(void)
{
    if (!mark[0])
        return;
    char to[VFS_PATH_MAX];
    vfs_join(to, sizeof to, cwd, vfs_basename(mark));
    vfs_entry_t e;
    if (vfs_stat(to, &e) == 0) {
        ui_message("A file with that name is already here.");
        return;
    }
    int r = mark_move ? vfs_rename(mark, to) : copy_file(mark, to);
    if (r && mark_move)                    /* across volumes: copy, then delete */
        r = copy_file(mark, to) || vfs_remove(mark);
    if (r)
        ui_message("Copy failed (card full?).");
    else
        app_status(mark_move ? "Moved" : "Copied");
    mark[0] = 0;
    reload();
}

static void item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)ctx;
    fent_t *e = &ents[i];
    char date[16] = "", size[16] = "";
    if (strcmp(e->name, "..")) {
        fmt_date(date, sizeof date, e->mtime);
        if (!e->dir) {
            if (e->size < 10000)
                snprintf(size, sizeof size, "%u", (unsigned)e->size);
            else if (e->size < 10000000)
                snprintf(size, sizeof size, "%uK", (unsigned)(e->size / 1024));
            else
                snprintf(size, sizeof size, "%uM", (unsigned)(e->size / 1048576));
        }
    }
    char name[66];
    snprintf(name, sizeof name, "%s%s", e->name, e->dir ? "/" : "");
    snprintf(out, (size_t)n, "%-52.52s %8s  %s", name, e->dir ? "<dir>" : size, date);
    if (e->dir && *attr == A_NORMAL)
        *attr = A_BRIGHT;
}

static void files_draw(void)
{
    int top = term_app_top();
    char head[TERM_COLS + 1];
    long long fr = vfs_free(str_starts(cwd, "/sd") ? "/sd" : "/emmc");
    snprintf(head, sizeof head, " %s", cwd);
    term_fill(0, top, TERM_COLS, 1, ' ', A_INVERSE);
    term_puts(0, top, A_INVERSE, head);
    if (fr >= 0) {
        char f[32];
        snprintf(f, sizeof f, "%lld MB free ", fr / 1048576);
        term_puts(TERM_COLS - (int)strlen(f), top, A_INVERSE, f);
    }
    list_draw(&list, 0, top + 1, TERM_COLS, term_app_rows() - 1, item, NULL);
    if (mark[0]) {
        char m[TERM_COLS + 1];
        snprintf(m, sizeof m, " %s %s: go to a folder and press F4 to put it there", mark_move ? "Moving" : "Copying",
                 vfs_basename(mark));
        term_fill(0, term_app_bottom(), TERM_COLS, 1, ' ', A_INVERSE);
        term_puts(0, term_app_bottom(), A_INVERSE, m);
    }
    app_footer("Enter Open|F2 Rename|F3 Copy|F4 Paste|F5 Move|F7 Folder|F8 Delete|Tab SD/eMMC");
}

static void files_key(int key)
{
    if (list_key(&list, key)) {
        app_redraw();
        return;
    }
    char p[VFS_PATH_MAX];
    bool file = list.sel >= 0 && !ents[list.sel].dir;
    switch (key) {
    case KEY_ENTER: open_sel(); return;
    case KEY_BACKSPACE:
        if (nents && !strcmp(ents[0].name, "..")) {
            list.sel = 0;
            open_sel();
        }
        return;
    case KEY_ESC:
        if (mark[0]) {
            mark[0] = 0;
            app_redraw();
        } else
            app_back();
        return;
    case KEY_TAB:
        str_copy(cwd, str_starts(cwd, "/sd") ? "/emmc" : "/sd", sizeof cwd);
        list.sel = 0;
        list.top = 0;
        reload();
        return;
    case KEY_F2:
        if (list.sel >= 0 && strcmp(ents[list.sel].name, ".."))
            ui_prompt("Rename to", ents[list.sel].name, rename_cb, NULL);
        return;
    case KEY_F3:
    case KEY_F5:
        if (file) {
            sel_path(mark, sizeof mark);
            mark_move = key == KEY_F5;
            app_redraw();
        }
        return;
    case KEY_F4: paste(); return;
    case KEY_F7: ui_prompt("New folder name", "", mkdir_cb, NULL); return;
    case KEY_F8:
    case KEY_DELETE:
        if (list.sel >= 0 && strcmp(ents[list.sel].name, "..")) {
            char q[120];
            snprintf(q, sizeof q, "Delete %s?", ents[list.sel].name);
            ui_confirm(q, delete_cb, NULL);
        }
        return;
    case KEY_CTRL_('p'):
        if (file) {
            sel_path(p, sizeof p);
            long n = vfs_read_all(p, pbuf, PRINT_MAX);
            if (n >= PRINT_MAX)
                app_status("Printing the first 128 KB only");
            int pages = n >= 0 ? print_text(p, pbuf, (size_t)n) : -1;
            app_status(pages >= 0 ? "Printed" : "Printer not ready");
        }
        return;
    }
}

static void files_enter(const char *arg)
{
    ents = app_mem(sizeof *ents * MAXF);
    pbuf = app_mem(PRINT_MAX);
    if (arg && *arg)
        str_copy(cwd, arg, sizeof cwd);
    if (!vfs_mounted(str_starts(cwd, "/sd") ? "/sd" : "/emmc"))
        str_copy(cwd, HOME, sizeof cwd);
    reload();
}

const app_t app_files = {
    .id = "files", .title = "Files", .blurb = "Browse, copy and print files on the eMMC and SD card",
    .enter = files_enter, .key = files_key, .draw = files_draw,
};

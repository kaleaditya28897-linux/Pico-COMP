/* Notes: quick notes with full-text search, a dated journal and outlines.
 * Files live in /emmc/notes (journal entries in /emmc/notes/journal/YYYY-MM-DD.txt). Outline files
 * (.otl) use Tab / Shift+Tab to indent and outdent the current line and Alt+Up / Alt+Down to move it. */
#include <stdio.h>
#include <stdlib.h>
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

#define NOTE_MAX (64 * 1024)
#define NOTES_MAX 300

typedef struct {
    char name[48];
    bool journal;          /* in notes/journal */
    time_t mtime;
    char preview[64];
} note_t;

typedef struct {           /* in the app arena while Notes is in front */
    note_t notes[NOTES_MAX];
    int shown[NOTES_MAX];
    tedit_t te;
    char mem[NOTE_MAX];
} nstate_t;
static nstate_t *N;
_Static_assert(sizeof(nstate_t) <= APP_ARENA, "must fit the app arena");
#define notes (N->notes)
#define shown (N->shown)
#define te (N->te)
static int nnotes;
static int nshown;
static ui_list_t list;
static char search[64];
static bool editing;
static char path[VFS_PATH_MAX];
static bool outline;
static size_t saved_cur;

static void note_path(const note_t *n, char *out, size_t size);

static const char *dir(void) { return vfs_app_dir("notes"); }

static void preview_of(const char *p, char *out, size_t n)
{
    char buf[200];
    long len = vfs_read_all(p, buf, sizeof buf - 1);
    out[0] = 0;
    if (len <= 0)
        return;
    buf[len] = 0;
    for (char *s = buf; *s; s++)
        if (*s == '\n' || *s == '\t')
            *s = ' ';
    str_copy(out, str_trim(buf), n);
}

static void add_note(const vfs_entry_t *e, void *ctx)
{
    if (nnotes >= NOTES_MAX || e->dir || str_ends(e->name, ".new") || strlen(e->name) >= sizeof notes[0].name)
        return;
    note_t *n = &notes[nnotes++];
    str_copy(n->name, e->name, sizeof n->name);
    n->journal = ctx != NULL;
    n->mtime = e->mtime;
    char p[VFS_PATH_MAX];
    note_path(n, p, sizeof p);
    preview_of(p, n->preview, sizeof n->preview);
}

static void note_path(const note_t *n, char *out, size_t size)
{
    char d[VFS_PATH_MAX];
    if (n->journal)
        vfs_join(d, sizeof d, dir(), "journal");
    else
        str_copy(d, dir(), sizeof d);
    vfs_join(out, size, d, n->name);
}

static int by_time(const void *a, const void *b)
{
    const note_t *x = &notes[*(const int *)a], *y = &notes[*(const int *)b];
    return x->mtime < y->mtime ? 1 : x->mtime > y->mtime ? -1 : strcmp(x->name, y->name);
}

/* full-text search: the name, or anywhere in the file */
static bool matches(const note_t *n)
{
    if (!search[0] || str_istr(n->name, search))
        return true;
    char p[VFS_PATH_MAX];
    note_path(n, p, sizeof p);
    return vfs_file_contains(p, search);
}

static void reload(void)
{
    nnotes = 0;
    char j[VFS_PATH_MAX];
    vfs_list(dir(), add_note, NULL);
    vfs_join(j, sizeof j, dir(), "journal");
    vfs_list(j, add_note, (void *)1);
    nshown = 0;
    for (int i = 0; i < nnotes; i++)
        if (matches(&notes[i]))
            shown[nshown++] = i;
    qsort(shown, (size_t)nshown, sizeof shown[0], by_time);
    list.count = nshown;
    list_fix(&list);
    app_redraw();
}

static void open_note(const char *p)
{
    te_init(&te, N->mem, NOTE_MAX);
    if (te_load(&te, p) >= NOTE_MAX - 1) {
        te.readonly = true;
        app_status("Note too large: opened read-only");
    }
    te_goto(&te, te_len(&te));
    str_copy(path, p, sizeof path);
    outline = str_ends(p, ".otl");
    te.wrap = !outline;
    editing = true;
    cfg_set("notes_open", path);         /* reopened after a restart (instant resume) */
    app_redraw();
}

static void close_note(void)
{
    if (!editing)
        return;
    if (te.modified) {
        const char *t = te_text(&te);
        size_t len = te_len(&te);
        if (len == 0)
            vfs_remove(path);            /* an emptied note goes away */
        else if (vfs_write_all(path, t, len))
            ui_message("Could not save the note.");
        te.modified = false;
    }
    editing = false;
    cfg_set("notes_open", "");
    reload();
}

static void new_cb(const char *name, void *ctx)
{
    (void)ctx;
    if (!name || !*name)
        return;
    char n[64], p[VFS_PATH_MAX];
    int k = 0;
    for (const char *s = name; *s && k < 50; s++)
        n[k++] = (*s == '/' || *s == ' ') ? '-' : *s;
    n[k] = 0;
    if (!strchr(n, '.'))
        str_cat(n, ".txt", sizeof n);
    vfs_join(p, sizeof p, dir(), n);
    open_note(p);
}

static void new_outline_cb(const char *name, void *ctx)
{
    if (!name || !*name)
        return;
    char n[64];
    str_copy(n, name, sizeof n - 5);
    char *dot = strrchr(n, '.');
    if (dot)
        *dot = 0;
    str_cat(n, ".otl", sizeof n);
    new_cb(n, ctx);
}

static void journal_today(void)
{
    char d[16], p[VFS_PATH_MAX], j[VFS_PATH_MAX];
    fmt_date(d, sizeof d, local_now());
    vfs_join(j, sizeof j, dir(), "journal");
    vfs_mkdirs(j);
    snprintf(p, sizeof p, "%s/%s.txt", j, d);
    open_note(p);
    if (te_len(&te) == 0) {               /* a heading for a new day */
        char head[64];
        int y, m, dd, wd;
        date_split(local_now(), &y, &m, &dd, NULL, NULL, NULL, &wd);
        snprintf(head, sizeof head, "%s %d %s %d\n\n", day_name(wd), dd, month_name(m), y);
        te_insert(&te, head, strlen(head));
    }
    /* a time stamp for this entry */
    char t[16];
    fmt_time(t, sizeof t, local_now());
    char stamp[24];
    snprintf(stamp, sizeof stamp, "%s%s  ", te_len(&te) && te_at(&te, te_len(&te) - 1) != '\n' ? "\n" : "", t);
    te_goto(&te, te_len(&te));
    te_insert(&te, stamp, strlen(stamp));
}

static void search_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (s)
        str_copy(search, s, sizeof search);
    reload();
}

static void delete_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (yes && list.sel >= 0 && list.sel < nshown) {
        char p[VFS_PATH_MAX];
        note_path(&notes[shown[list.sel]], p, sizeof p);
        vfs_remove(p);
    }
    reload();
}

static void item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)attr;
    (void)ctx;
    note_t *no = &notes[shown[i]];
    char d[16];
    fmt_date(d, sizeof d, no->mtime);
    char name[40];
    str_copy(name, no->name, sizeof name);
    char *dot = strrchr(name, '.');
    if (dot && strcmp(dot, ".otl"))
        *dot = 0;
    snprintf(out, (size_t)n, "%-24.24s %s  %s", name, d, no->preview);
}

/* outline helpers: indent / outdent / move the current line */
static size_t line_start(size_t p)
{
    while (p > 0 && te_at(&te, p - 1) != '\n')
        p--;
    return p;
}

static size_t line_end(size_t p)
{
    size_t len = te_len(&te);
    while (p < len && te_at(&te, p) != '\n')
        p++;
    return p;
}

static void outline_key(int key)
{
    size_t s = line_start(te.cur);
    if (key == KEY_TAB) {
        size_t c = te.cur;
        te_goto(&te, s);
        te_insert(&te, "  ", 2);
        te_goto(&te, c + 2);
    } else if (key == (KEY_TAB | KEY_SHIFT)) {
        int n = 0;
        while (n < 2 && te_at(&te, s + (size_t)n) == ' ')
            n++;
        size_t c = te.cur;
        te_delete(&te, s, (size_t)n);
        te_goto(&te, c >= s + (size_t)n ? c - (size_t)n : s);
    } else if (key == (KEY_ALT | KEY_UP) || key == (KEY_ALT | KEY_DOWN)) {
        size_t e = line_end(te.cur);
        size_t len = te_len(&te);
        if (key == (KEY_ALT | KEY_UP) && s == 0)
            return;
        if (key == (KEY_ALT | KEY_DOWN) && e >= len)
            return;
        char line[512];
        size_t n = te_copy(&te, s, e - s < sizeof line ? e - s : sizeof line, line);
        size_t col = te.cur - s;
        /* remove the line with its newline, then insert it above / below the neighbour */
        if (e < len)
            te_delete(&te, s, n + 1);
        else {
            te_delete(&te, s - 1, n + 1);
            s--;
        }
        size_t at;
        if (key == (KEY_ALT | KEY_UP))
            at = line_start(s > 0 ? s - 1 : 0);
        else {
            at = line_end(s);
            if (at < te_len(&te))
                at++;
        }
        te_goto(&te, at);
        bool at_end = at >= te_len(&te) && at > 0 && te_at(&te, at - 1) != '\n';
        if (at_end)
            te_insert(&te, "\n", 1);
        te_insert(&te, line, n);
        if (!at_end)
            te_insert(&te, "\n", 1);
        te_goto(&te, at + (at_end ? 1 : 0) + col);
    }
}

static void notes_draw(void)
{
    int top = term_app_top();
    if (editing) {
        term_fill(0, top, TERM_COLS, 1, ' ', A_INVERSE);
        term_printf(0, top, A_INVERSE, " %s%s", vfs_basename(path), te.modified ? " *" : "");
        te_draw(&te, 0, top + 1, TERM_COLS, term_app_rows() - 1, true);
        app_footer(outline ? "Esc Close|Tab Indent|Shift+Tab Outdent|Alt+Up/Down Move line|^P Print"
                           : "Esc Close (saves)|^F Find|^P Print");
        return;
    }
    term_printf(1, top, A_BRIGHT, "%d notes%s%s", nshown, search[0] ? "   matching: " : "", search);
    list_draw(&list, 0, top + 1, TERM_COLS, term_app_rows() - 1, item, NULL);
    if (!nshown)
        term_puts(4, top + 3, A_DIM, search[0] ? "No note contains that." : "No notes yet. N = new note, J = today's journal.");
    app_footer("N New|J Journal|O New outline|Enter Open|F Search|Del Delete|Esc Back");
}

static char find_text[64];
static void find_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (s && *s) {
        str_copy(find_text, s, sizeof find_text);
        if (!te_find(&te, s, false))
            app_status("Not found");
    }
    app_redraw();
}

static void notes_key(int key)
{
    if (editing) {
        if (key == KEY_ESC)
            close_note();
        else if (key == KEY_CTRL_('p'))
            app_status(print_text(path, te_text(&te), te_len(&te)) >= 0 ? "Printed" : "Printer not ready");
        else if (key == KEY_CTRL_('f'))
            ui_prompt("Find", find_text, find_cb, NULL);
        else if (key == KEY_CTRL_('s')) {
            if (vfs_write_all(path, te_text(&te), te_len(&te)) == 0) {
                te.modified = false;
                app_status("Saved");
            }
        } else if (outline && (key == KEY_TAB || key == (KEY_TAB | KEY_SHIFT) || key == (KEY_ALT | KEY_UP) ||
                               key == (KEY_ALT | KEY_DOWN)))
            outline_key(key);
        else
            te_key(&te, key);
        app_redraw();
        return;
    }
    if (list_key(&list, key)) {
        app_redraw();
        return;
    }
    switch (key) {
    case KEY_ESC: app_back(); break;
    case 'n': case 'N': case KEY_INSERT: ui_prompt("Note name", "", new_cb, NULL); break;
    case 'o': case 'O': ui_prompt("Outline name", "", new_outline_cb, NULL); break;
    case 'j': case 'J': journal_today(); break;
    case 'f': case 'F': case KEY_CTRL_('f'): ui_prompt("Search all notes for", search, search_cb, NULL); break;
    case KEY_ENTER:
        if (list.sel >= 0 && list.sel < nshown) {
            char p[VFS_PATH_MAX];
            note_path(&notes[shown[list.sel]], p, sizeof p);
            open_note(p);
        }
        break;
    case KEY_DELETE:
        if (list.sel >= 0 && list.sel < nshown)
            ui_confirm("Delete this note?", delete_cb, NULL);
        break;
    }
}

static void notes_enter(const char *arg)
{
    N = app_mem(sizeof *N);
    reload();
    if (arg && *arg)
        open_note(arg);
    else if (editing) {                      /* back into the note we left */
        open_note(path);
        if (saved_cur <= te_len(&te))
            te_goto(&te, saved_cur);
    } else {                                 /* after a restart: the note that was open */
        char last[VFS_PATH_MAX];
        str_copy(last, cfg_get("notes_open", ""), sizeof last);
        vfs_entry_t e;
        if (*last && vfs_stat(last, &e) == 0)
            open_note(last);
    }
}

static void notes_save(void)
{
    if (editing && te.modified) {
        if (vfs_write_all(path, te_text(&te), te_len(&te)) == 0)
            te.modified = false;
    }
}

static void notes_leave(void)
{
    notes_save();
    if (editing)
        saved_cur = te.cur;
}

const app_t app_notes = {
    .id = "notes", .title = "Notes", .blurb = "Quick notes, search, journal and outlines",
    .enter = notes_enter, .leave = notes_leave, .key = notes_key, .draw = notes_draw, .save = notes_save,
};

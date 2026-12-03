/* To-do: tasks in todo.txt format (/emmc/todo.txt), readable on any computer:
 *   x 2026-12-03 2026-12-01 (A) Call the plumber due:2026-12-05 +house @phone
 * done mark and completion date, creation date, priority (A)-(Z), text with +project, @context and
 * due:YYYY-MM-DD. The Calendar shows tasks on their due dates. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/mem.h"
#include "comp/services.h"
#include "comp/term.h"
#include "comp/todo.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define TODO_FILE HOME "/todo.txt"

static todo_t *items;              /* in the app arena: TODO_MAX */
static int nitems;
static int *order;
static int nshown;
static ui_list_t list;
static bool hide_done;
static char filter[64];
static bool dirty, loaded;

/* ---- parse / format (also used by the Calendar) ---- */

bool todo_parse(const char *line, todo_t *t)
{
    memset(t, 0, sizeof *t);
    const char *p = line;
    while (*p == ' ')
        p++;
    if (!*p)
        return false;
    if (p[0] == 'x' && p[1] == ' ') {
        t->done = true;
        p += 2;
        int y, m, d;
        if (sscanf(p, "%d-%d-%d", &y, &m, &d) == 3 && strlen(p) >= 10) {
            memcpy(t->done_date, p, 10);
            p += 10;
            while (*p == ' ')
                p++;
        }
    }
    if (p[0] == '(' && isupper((unsigned char)p[1]) && p[2] == ')' && p[3] == ' ') {
        t->pri = p[1];
        p += 4;
    }
    int y, m, d;
    if (sscanf(p, "%d-%d-%d", &y, &m, &d) == 3 && strlen(p) >= 11 && p[10] == ' ') {
        memcpy(t->created, p, 10);
        p += 11;
    }
    str_copy(t->text, p, sizeof t->text);
    const char *due = strstr(t->text, "due:");
    if (due && sscanf(due + 4, "%d-%d-%d", &y, &m, &d) == 3)
        memcpy(t->due, due + 4, 10);
    return true;
}

void todo_format(const todo_t *t, char *out, size_t n)
{
    char pri[6] = "";
    if (t->pri)
        snprintf(pri, sizeof pri, "(%c) ", t->pri);
    snprintf(out, n, "%s%s%s%s%s%s%s", t->done ? "x " : "", t->done && t->done_date[0] ? t->done_date : "",
             t->done && t->done_date[0] ? " " : "", pri, t->created[0] ? t->created : "", t->created[0] ? " " : "",
             t->text);
}

int todo_load_all(todo_t *out, int max)
{
    vfile_t *f = vf_open(TODO_FILE, "r");
    if (!f)
        return 0;
    int n = 0;
    char line[300];
    while (n < max && vf_gets(f, line, sizeof line) >= 0)
        if (todo_parse(line, &out[n]))
            n++;
    vf_close(f);
    return n;
}

/* ---- app ---- */

static void load(void)
{
    nitems = todo_load_all(items, TODO_MAX);
    loaded = true;
    dirty = false;
}

static void save(void)
{
    if (!dirty)
        return;
    vfile_t *f = vfs_create(TODO_FILE);
    bool ok = f != NULL;
    for (int i = 0; ok && i < nitems; i++) {
        char line[320];
        todo_format(&items[i], line, sizeof line);
        ok = vf_printf(f, "%s\n", line) >= 0;
    }
    if (f && vfs_commit(f, TODO_FILE, ok) == 0)
        dirty = false;
    else
        ui_message("Could not save the to-do list.");
}

static int cmp(const void *a, const void *b)
{
    const todo_t *x = &items[*(const int *)a], *y = &items[*(const int *)b];
    if (x->done != y->done)
        return x->done ? 1 : -1;
    char px = x->pri ? x->pri : 'z', py = y->pri ? y->pri : 'z';
    if (px != py)
        return px - py;
    const char *dx = x->due[0] ? x->due : "9999", *dy = y->due[0] ? y->due : "9999";
    int c = strcmp(dx, dy);
    if (c)
        return c;
    return *(const int *)a - *(const int *)b;
}

static void rebuild(void)
{
    nshown = 0;
    for (int i = 0; i < nitems; i++) {
        if (hide_done && items[i].done)
            continue;
        if (filter[0] && !str_istr(items[i].text, filter))
            continue;
        order[nshown++] = i;
    }
    qsort(order, (size_t)nshown, sizeof order[0], cmp);
    list.count = nshown;
    list_fix(&list);
    app_redraw();
}

static todo_t *cur(void) { return list.sel >= 0 && list.sel < nshown ? &items[order[list.sel]] : NULL; }

static void today(char *out)
{
    fmt_date(out, 11, local_now());
}

static void item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)ctx;
    todo_t *t = &items[order[i]];
    char td[11];
    today(td);
    char due[24] = "";
    if (t->due[0]) {
        if (strcmp(t->due, td) < 0 && !t->done)
            snprintf(due, sizeof due, "LATE %s", t->due + 5);
        else if (!strcmp(t->due, td))
            str_copy(due, "today", sizeof due);
        else
            str_copy(due, t->due, sizeof due);
    }
    /* text without the due: tag */
    char text[200];
    str_copy(text, t->text, sizeof text);
    char *d = strstr(text, "due:");
    if (d) {
        char *e = strchr(d, ' ');
        if (e)
            memmove(d, e + 1, strlen(e + 1) + 1);
        else
            *d = 0;
        str_trim(text);
    }
    snprintf(out, (size_t)n, "[%c] %c %-56.56s %s", t->done ? 'x' : ' ', t->pri ? t->pri : ' ', text, due);
    if (t->done && *attr == A_NORMAL)
        *attr = A_DIM;
    else if (!strcmp(due, "today") || str_starts(due, "LATE"))
        if (*attr == A_NORMAL)
            *attr = A_BRIGHT;
}

static void todo_draw(void)
{
    int top = term_app_top();
    int open = 0;
    for (int i = 0; i < nitems; i++)
        open += !items[i].done;
    term_printf(1, top, A_BRIGHT, "%d open, %d done%s%s%s", open, nitems - open, filter[0] ? "   filter: " : "",
                filter, hide_done ? "   (done hidden)" : "");
    list_draw(&list, 0, top + 1, TERM_COLS, term_app_rows() - 1, item, NULL);
    if (!nshown)
        term_puts(4, top + 3, A_DIM, "Nothing to do. Press N to add a task.");
    app_footer("N New|Enter Edit|Space Done|+/- Priority|D Due|Del Delete|F Filter|H Hide done");
}

static void add_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (!s || !*s || nitems >= TODO_MAX)
        return;
    todo_t t;
    char line[300];
    snprintf(line, sizeof line, "%s", s);
    todo_parse(line, &t);
    if (!t.created[0])
        today(t.created);
    items[nitems++] = t;
    dirty = true;
    save();
    rebuild();
}

static void edit_cb(const char *s, void *ctx)
{
    (void)ctx;
    todo_t *t = cur();
    if (!s || !t)
        return;
    str_copy(t->text, s, sizeof t->text);
    todo_t tmp;
    todo_parse(s, &tmp);
    memcpy(t->due, tmp.due, sizeof t->due);
    dirty = true;
    save();
    rebuild();
}

static void due_cb(const char *s, void *ctx)
{
    (void)ctx;
    todo_t *t = cur();
    if (!s || !t)
        return;
    /* drop any due: tag, then add the new one */
    char *d = strstr(t->text, "due:");
    if (d) {
        char *e = strchr(d, ' ');
        if (e)
            memmove(d, e + 1, strlen(e + 1) + 1);
        else
            *d = 0;
        str_trim(t->text);
    }
    t->due[0] = 0;
    int y, m, dd;
    if (*s && parse_date(s, &y, &m, &dd)) {
        str_cat(t->text, " due:", sizeof t->text);
        str_cat(t->text, s, sizeof t->text);
        str_copy(t->due, s, sizeof t->due);
    } else if (*s)
        ui_message("Use YYYY-MM-DD.");
    dirty = true;
    save();
    rebuild();
}

static void filter_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (s)
        str_copy(filter, s, sizeof filter);
    rebuild();
}

static void delete_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (!yes || list.sel < 0)
        return;
    int i = order[list.sel];
    memmove(&items[i], &items[i + 1], sizeof items[0] * (size_t)(nitems - i - 1));
    nitems--;
    dirty = true;
    save();
    rebuild();
}

static void todo_key(int key)
{
    if (list_key(&list, key)) {
        app_redraw();
        return;
    }
    todo_t *t = cur();
    switch (key) {
    case KEY_ESC: app_back(); return;
    case 'n': case 'N': case KEY_INSERT:
        ui_prompt("New task (+project @context due:YYYY-MM-DD)", "", add_cb, NULL);
        return;
    case KEY_ENTER:
        if (t)
            ui_prompt("Edit task", t->text, edit_cb, NULL);
        return;
    case ' ':
        if (t) {
            t->done = !t->done;
            if (t->done)
                today(t->done_date);
            else
                t->done_date[0] = 0;
            dirty = true;
            save();
            rebuild();
        }
        return;
    case '+': case '-':
        if (t) {
            if (key == '+')
                t->pri = !t->pri ? 'C' : t->pri > 'A' ? (char)(t->pri - 1) : 'A';
            else
                t->pri = !t->pri ? 0 : t->pri < 'C' ? (char)(t->pri + 1) : 0;
            dirty = true;
            save();
            rebuild();
        }
        return;
    case 'd': case 'D':
        if (t)
            ui_prompt("Due date (YYYY-MM-DD, empty = none)", t->due, due_cb, NULL);
        return;
    case KEY_DELETE:
        if (t)
            ui_confirm("Delete this task?", delete_cb, NULL);
        return;
    case 'f': case 'F': case KEY_CTRL_('f'):
        ui_prompt("Show tasks containing (empty = all)", filter, filter_cb, NULL);
        return;
    case 'h': case 'H':
        hide_done = !hide_done;
        rebuild();
        return;
    case KEY_CTRL_('p'): {
        size_t cap, n = 0;
        char *buf = scratch(&cap);
        for (int i = 0; i < nshown && n + TERM_COLS + 2 < cap; i++) {
            char line[TERM_COLS + 1];
            uint8_t a = A_NORMAL;
            item(i, line, sizeof line, &a, NULL);
            n += (size_t)snprintf(buf + n, cap - n, "%s\n", line);
        }
        app_status(print_text("todo", buf, n) >= 0 ? "Printed" : "Printer not ready");
        return;
    }
    }
}

static void todo_enter(const char *arg)
{
    (void)arg;
    items = app_mem(sizeof *items * TODO_MAX);
    order = app_mem(sizeof *order * TODO_MAX);
    load();
    rebuild();
}

static void todo_leave(void) { save(); }

const app_t app_todo = {
    .id = "todo", .title = "To-do", .blurb = "Tasks with priorities and due dates (todo.txt)",
    .enter = todo_enter, .leave = todo_leave, .key = todo_key, .draw = todo_draw, .save = todo_leave,
};

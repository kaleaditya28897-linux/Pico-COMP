/* Calendar: month view, day agenda, repeating events and alarms (the scheduler).
 * Events: /emmc/calendar.txt, one per line:  date|time|repeat|alarm|text
 *   2026-12-03|14:00|weekly|15|Dentist        time "" = all day; repeat none/daily/weekly/monthly/yearly;
 *                                              alarm = minutes before ("" = none)
 * To-do items appear on their due dates. Alarms run in the background (beep + message), whichever app is
 * in front. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/mem.h"
#include "comp/services.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/todo.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define CAL_FILE HOME "/calendar.txt"
#define EV_MAX 400

typedef enum { R_NONE, R_DAILY, R_WEEKLY, R_MONTHLY, R_YEARLY } repeat_t;
static const char *const repeat_names[] = {"none", "daily", "weekly", "monthly", "yearly"};

typedef struct {
    int y, m, d;
    int hh, mm;            /* hh < 0: all day */
    repeat_t rep;
    int alarm;             /* minutes before, < 0 none */
    char text[120];
} event_t;

static event_t *ev;              /* in the app arena while Calendar is in front: EV_MAX */
static int nev;
static bool dirty;
static int sy, sm, sd;     /* selected day */
static bool day_view;
static ui_list_t dlist;
static int *day_idx;       /* EV_MAX + TODO_MAX entries: >= 0 event index, < 0 = -(todo index + 1) */
static int nday;
static todo_t *todos;      /* TODO_MAX */
static int ntodos;

/* alarms are checked in the background, so they have their own small table */
#define ALARMS_MAX 48
static event_t alarms[ALARMS_MAX];
static char fired[ALARMS_MAX][11];   /* date each alarm last fired */
static int nalarms;
static bool alarms_loaded;

static bool parse_event(char *line, event_t *e)
{
    char *fl[5];
    if (str_split(line, '|', fl, 5) < 5 || !parse_date(fl[0], &e->y, &e->m, &e->d))
        return false;
    if (!parse_time(fl[1], &e->hh, &e->mm))
        e->hh = e->mm = -1;
    e->rep = R_NONE;
    for (int r = 0; r < 5; r++)
        if (!strcmp(fl[2], repeat_names[r]))
            e->rep = (repeat_t)r;
    e->alarm = *fl[3] ? atoi(fl[3]) : -1;
    str_copy(e->text, fl[4], sizeof e->text);
    return true;
}

static void load(void)
{
    nev = 0;
    vfile_t *f = vf_open(CAL_FILE, "r");
    if (f) {
        char line[200];
        while (nev < EV_MAX && vf_gets(f, line, sizeof line) >= 0)
            if (parse_event(line, &ev[nev]))
                nev++;
        vf_close(f);
    }
    dirty = false;
}

static uint32_t alarm_id(const event_t *e)
{
    uint32_t h = 2166136261u;          /* FNV-1a over the time and the text */
    h = (h ^ (uint8_t)e->hh) * 16777619u;
    h = (h ^ (uint8_t)e->mm) * 16777619u;
    for (const char *s = e->text; *s; s++)
        h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

static void alarms_rebuild(void)
{
    struct {
        uint32_t id;                   /* time and text, hashed */
        char fired[11];
    } old[ALARMS_MAX];                 /* 720 bytes of stack */
    int nold = nalarms;
    for (int i = 0; i < nold; i++) {
        old[i].id = alarm_id(&alarms[i]);
        memcpy(old[i].fired, fired[i], sizeof old[i].fired);
    }
    nalarms = 0;
    memset(fired, 0, sizeof fired);
    vfile_t *f = vf_open(CAL_FILE, "r");
    if (f) {
        char line[200];
        event_t e;
        while (nalarms < ALARMS_MAX && vf_gets(f, line, sizeof line) >= 0)
            if (parse_event(line, &e) && e.alarm >= 0 && e.hh >= 0) {
                /* an alarm that already rang today must not ring again after an edit elsewhere */
                uint32_t id = alarm_id(&e);
                for (int i = 0; i < nold; i++)
                    if (old[i].id == id)
                        str_copy(fired[nalarms], old[i].fired, sizeof fired[0]);
                alarms[nalarms++] = e;
            }
        vf_close(f);
    }
    alarms_loaded = true;
}

static void save(void)
{
    if (!dirty)
        return;
    vfile_t *f = vfs_create(CAL_FILE);
    bool ok = f != NULL;
    for (int i = 0; ok && i < nev; i++) {
        event_t *e = &ev[i];
        char t[8] = "", a[8] = "";
        if (e->hh >= 0)
            snprintf(t, sizeof t, "%02d:%02d", e->hh, e->mm);
        if (e->alarm >= 0)
            snprintf(a, sizeof a, "%d", e->alarm);
        ok = vf_printf(f, "%04d-%02d-%02d|%s|%s|%s|%s\n", e->y, e->m, e->d, t, repeat_names[e->rep], a, e->text) >= 0;
    }
    if (f && vfs_commit(f, CAL_FILE, ok) == 0)
        dirty = false;
    else
        ui_message("Could not save the calendar.");
    alarms_rebuild();
}

static bool on_day(const event_t *e, int y, int m, int d)
{
    long a = (long)(date_make(e->y, e->m, e->d, 0, 0, 0) / 86400), b = (long)(date_make(y, m, d, 0, 0, 0) / 86400);
    if (b < a)
        return false;
    switch (e->rep) {
    case R_NONE: return a == b;
    case R_DAILY: return true;
    case R_WEEKLY: return (b - a) % 7 == 0;
    case R_MONTHLY: return e->d == d;
    case R_YEARLY: return e->d == d && e->m == m;
    }
    return false;
}

static int ev_cmp(const void *x, const void *y)
{
    int a = *(const int *)x, b = *(const int *)y;
    if (a < 0 || b < 0)
        return (a < 0) - (b < 0);            /* to-do items after events */
    int ta = ev[a].hh * 60 + ev[a].mm, tb = ev[b].hh * 60 + ev[b].mm;
    return ta != tb ? ta - tb : a - b;
}

static void build_day(void)
{
    char ds[11];
    snprintf(ds, sizeof ds, "%04d-%02d-%02d", sy, sm, sd);
    nday = 0;
    for (int i = 0; i < nev; i++)
        if (on_day(&ev[i], sy, sm, sd))
            day_idx[nday++] = i;
    for (int i = 0; i < ntodos; i++)
        if (!todos[i].done && !strcmp(todos[i].due, ds))
            day_idx[nday++] = -(i + 1);
    qsort(day_idx, (size_t)nday, sizeof day_idx[0], ev_cmp);
    dlist.count = nday;
    list_fix(&dlist);
}

static int count_on(int y, int m, int d)
{
    char ds[11];
    snprintf(ds, sizeof ds, "%04d-%02d-%02d", y, m, d);
    int n = 0;
    for (int i = 0; i < nev; i++)
        n += on_day(&ev[i], y, m, d);
    for (int i = 0; i < ntodos; i++)
        n += !todos[i].done && !strcmp(todos[i].due, ds);
    return n;
}

static void go_today(void)
{
    time_t now = local_now();
    if (now < 86400)
        now = date_make(2026, 1, 1, 0, 0, 0);
    date_split(now, &sy, &sm, &sd, NULL, NULL, NULL, NULL);
}

static void move_days(int n)
{
    time_t t = date_make(sy, sm, sd, 12, 0, 0) + (time_t)n * 86400;
    date_split(t, &sy, &sm, &sd, NULL, NULL, NULL, NULL);
}

static void move_months(int n)
{
    sm += n;
    while (sm > 12) { sm -= 12; sy++; }
    while (sm < 1) { sm += 12; sy--; }
    if (sd > days_in_month(sy, sm))
        sd = days_in_month(sy, sm);
}

static void agenda_item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)ctx;
    int k = day_idx[i];
    if (k < 0) {
        snprintf(out, (size_t)n, "  to-do  %s", todos[-k - 1].text);
        if (*attr == A_NORMAL)
            *attr = A_DIM;
        return;
    }
    event_t *e = &ev[k];
    char t[8] = "all day";
    if (e->hh >= 0)
        snprintf(t, sizeof t, "%02d:%02d", e->hh, e->mm);
    snprintf(out, (size_t)n, "%7s  %s%s%s%s", t, e->text, e->rep ? "  (" : "", e->rep ? repeat_names[e->rep] : "",
             e->rep ? ")" : "");
    if (e->alarm >= 0) {
        char a[24];
        snprintf(a, sizeof a, "  [alarm %d min]", e->alarm);
        str_cat(out, a, (size_t)n);
    }
}

static void cal_draw(void)
{
    int top = term_app_top();
    char title[40];
    snprintf(title, sizeof title, "%s %d", month_name(sm), sy);
    if (!day_view) {
        ui_center(top, A_BRIGHT, title);
        static const char *const wd = " Mon   Tue   Wed   Thu   Fri   Sat   Sun";
        int x0 = (TERM_COLS - 42) / 2;
        term_puts(x0, top + 1, A_DIM, wd);
        int wday;
        date_split(date_make(sy, sm, 1, 0, 0, 0), NULL, NULL, NULL, NULL, NULL, NULL, &wday);
        int col = (wday + 6) % 7;                    /* Monday first */
        int ty, tm, td;
        date_split(local_now(), &ty, &tm, &td, NULL, NULL, NULL, NULL);
        int row = 0;
        for (int d = 1; d <= days_in_month(sy, sm); d++) {
            int x = x0 + col * 6, y = top + 2 + row * 2;
            int n = count_on(sy, sm, d);
            uint8_t a = d == sd ? A_SELECT : (ty == sy && tm == sm && td == d) ? A_BRIGHT : A_NORMAL;
            char cell[8];
            snprintf(cell, sizeof cell, " %2d%s ", d, n ? "*" : " ");
            term_puts(x, y, a, cell);
            if (++col == 7) {
                col = 0;
                row++;
            }
        }
        /* agenda of the selected day underneath */
        build_day();
        int y = top + 2 + 12 + 1;
        char ds[40];
        int wd2;
        date_split(date_make(sy, sm, sd, 0, 0, 0), NULL, NULL, NULL, NULL, NULL, NULL, &wd2);
        snprintf(ds, sizeof ds, "%s %d %s", day_name(wd2), sd, month_name(sm));
        term_puts(2, y, A_BRIGHT, ds);
        ui_list_t tmp = {.count = nday, .sel = -1};
        list_draw(&tmp, 1, y + 1, TERM_COLS - 2, term_app_bottom() - y, agenda_item, NULL);
        app_footer("Arrows Day|PgUp/PgDn Month|T Today|Enter Day|N New event|Esc Back");
    } else {
        int wd2;
        date_split(date_make(sy, sm, sd, 0, 0, 0), NULL, NULL, NULL, NULL, NULL, NULL, &wd2);
        char head[64];
        snprintf(head, sizeof head, "%s %d %s %d", day_name(wd2), sd, month_name(sm), sy);
        ui_center(top, A_BRIGHT, head);
        build_day();
        list_draw(&dlist, 1, top + 2, TERM_COLS - 2, term_app_rows() - 2, agenda_item, NULL);
        if (!nday)
            term_puts(4, top + 3, A_DIM, "Nothing on this day. Press N to add an event.");
        app_footer("N New|Enter Edit|R Repeat|A Alarm|Del Delete|Left/Right Day|Esc Month");
    }
}

static int edit_idx = -1;

static void event_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (!s || !*s)
        return;
    event_t e = {.y = sy, .m = sm, .d = sd, .hh = -1, .mm = -1, .alarm = -1};
    if (edit_idx >= 0)
        e = ev[edit_idx];
    /* "HH:MM text" or "text" */
    int h, mi;
    char tm[8] = "";
    sscanf(s, "%7s", tm);
    if (parse_time(tm, &h, &mi)) {
        e.hh = h;
        e.mm = mi;
        s += strlen(tm);
        while (*s == ' ')
            s++;
    } else if (edit_idx < 0)
        e.hh = e.mm = -1;
    else {
        e.hh = e.mm = -1;
    }
    str_copy(e.text, s, sizeof e.text);
    if (edit_idx >= 0)
        ev[edit_idx] = e;
    else if (nev < EV_MAX)
        ev[nev++] = e;
    dirty = true;
    save();
    app_redraw();
}

static event_t *sel_event(void)
{
    if (!day_view || dlist.sel < 0 || dlist.sel >= nday || day_idx[dlist.sel] < 0)
        return NULL;
    return &ev[day_idx[dlist.sel]];
}

static void delete_cb(bool yes, void *ctx)
{
    (void)ctx;
    event_t *e = sel_event();
    if (!yes || !e)
        return;
    int i = (int)(e - ev);
    memmove(&ev[i], &ev[i + 1], sizeof ev[0] * (size_t)(nev - i - 1));
    nev--;
    dirty = true;
    save();
    app_redraw();
}

static void cal_key(int key)
{
    if (day_view) {
        if (list_key(&dlist, key)) {
            app_redraw();
            return;
        }
        event_t *e = sel_event();
        switch (key) {
        case KEY_ESC: day_view = false; break;
        case KEY_LEFT: move_days(-1); dlist.sel = 0; break;
        case KEY_RIGHT: move_days(1); dlist.sel = 0; break;
        case 'n': case 'N': case KEY_INSERT:
            edit_idx = -1;
            ui_prompt("New event (HH:MM text, or just text for all day)", "", event_cb, NULL);
            break;
        case KEY_ENTER:
            if (e) {
                char s[140];
                if (e->hh >= 0)
                    snprintf(s, sizeof s, "%02d:%02d %s", e->hh, e->mm, e->text);
                else
                    str_copy(s, e->text, sizeof s);
                edit_idx = (int)(e - ev);
                ui_prompt("Edit event", s, event_cb, NULL);
            } else if (dlist.sel >= 0 && dlist.sel < nday && day_idx[dlist.sel] < 0)
                app_open("todo", NULL);
            break;
        case 'r': case 'R':
            if (e) {
                e->rep = (repeat_t)((e->rep + 1) % 5);
                dirty = true;
                save();
            }
            break;
        case 'a': case 'A':
            if (e) {
                static const int steps[] = {-1, 0, 5, 15, 30, 60, 1440};
                int k = 0;
                while (k < COUNT(steps) && steps[k] != e->alarm)
                    k++;
                e->alarm = steps[(k + 1) % COUNT(steps)];
                dirty = true;
                save();
            }
            break;
        case KEY_DELETE:
            if (e)
                ui_confirm("Delete this event (all repeats)?", delete_cb, NULL);
            break;
        }
        app_redraw();
        return;
    }
    switch (key) {
    case KEY_ESC: app_back(); return;
    case KEY_LEFT: move_days(-1); break;
    case KEY_RIGHT: move_days(1); break;
    case KEY_UP: move_days(-7); break;
    case KEY_DOWN: move_days(7); break;
    case KEY_PGUP: move_months(-1); break;
    case KEY_PGDN: move_months(1); break;
    case 't': case 'T': go_today(); break;
    case KEY_ENTER: day_view = true; dlist.sel = 0; break;
    case 'n': case 'N': case KEY_INSERT:
        edit_idx = -1;
        ui_prompt("New event (HH:MM text, or just text for all day)", "", event_cb, NULL);
        break;
    default: return;
    }
    app_redraw();
}

static void cal_enter(const char *arg)
{
    (void)arg;
    ev = app_mem(sizeof *ev * EV_MAX);
    todos = app_mem(sizeof *todos * TODO_MAX);
    day_idx = app_mem(sizeof *day_idx * (EV_MAX + TODO_MAX));
    load();
    ntodos = todo_load_all(todos, TODO_MAX);
    if (!sy)
        go_today();
}

static void cal_leave(void) { save(); }

/* alarms: background, every tick */
static void cal_tick(void)
{
    static uint32_t last;
    if (sys_ms() - last < 1000)
        return;
    last = sys_ms();
    if (!alarms_loaded)
        alarms_rebuild();
    time_t now = local_now();
    if (now < 86400)
        return;
    int y, m, d, h, mi;
    date_split(now, &y, &m, &d, &h, &mi, NULL, NULL);
    char today[11];
    snprintf(today, sizeof today, "%04d-%02d-%02d", y, m, d);
    for (int i = 0; i < nalarms; i++) {
        event_t *e = &alarms[i];
        if (!strcmp(fired[i], today))
            continue;
        /* the alarm moment may be on an earlier day than the event (alarm = 1440 = a day before) */
        for (int back = 0; back <= e->alarm / 1440 + 1; back++) {
            int ey, em, ed;
            date_split(date_make(y, m, d, 12, 0, 0) + (time_t)back * 86400, &ey, &em, &ed, NULL, NULL, NULL, NULL);
            if (!on_day(e, ey, em, ed))
                continue;
            time_t at = date_make(ey, em, ed, e->hh, e->mm, 0) - (time_t)e->alarm * 60;
            if (now >= at && now < at + 120) {
                str_copy(fired[i], today, sizeof fired[i]);
                char msg[200];
                snprintf(msg, sizeof msg, "%02d:%02d  %s%s", e->hh, e->mm, e->text, e->alarm ? "" : "\n(now)");
                if (cfg_get_int("beep", 1))
                    for (int b = 0; b < 3; b++)
                        sys_beep(2000, 150);
                app_wake();
                ui_message(msg);
                app_status("Calendar alarm");
            }
        }
    }
}

const app_t app_cal = {
    .id = "cal", .title = "Calendar", .blurb = "Month view, appointments, repeats and alarms",
    .enter = cal_enter, .leave = cal_leave, .key = cal_key, .draw = cal_draw, .tick = cal_tick,
    .save = cal_leave, .background = true,
};

/* Time: a time tracker. Pick a project and press Enter to start timing it (any other stops);
 * Enter again stops. Sessions go to /emmc/timelog.csv, which opens in Sheet or on a computer:
 *     start,end,project
 *     2026-12-03 09:00,2026-12-03 10:30,Website
 * The running session survives switching apps and power-off (it is kept in settings). */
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

#define LOG_FILE HOME "/timelog.csv"
#define PROJ_FILE HOME "/projects.txt"
#define NPROJ 40

static char proj[NPROJ][32];
static int nproj;
static long today_s[NPROJ], week_s[NPROJ], month_s[NPROJ];
static ui_list_t list;
static char running[32];       /* "" = nothing running */
static time_t run_start;       /* local time */

static void load_running(void)
{
    char b[64];
    str_copy(b, cfg_get("track_running", ""), sizeof b);
    char *bar = strchr(b, '|');
    running[0] = 0;
    if (bar) {
        *bar = 0;
        str_copy(running, b, sizeof running);
        run_start = (time_t)atoll(bar + 1);
    }
}

static void save_running(void)
{
    char b[64] = "";
    if (running[0])
        snprintf(b, sizeof b, "%s|%lld", running, (long long)run_start);
    cfg_set("track_running", b);
    cfg_save();
}

static int find_proj(const char *name)
{
    for (int i = 0; i < nproj; i++)
        if (!strcmp(proj[i], name))
            return i;
    return -1;
}

static void save_projects(void)
{
    vfile_t *f = vfs_create(PROJ_FILE);
    if (!f)
        return;
    bool ok = true;
    for (int i = 0; i < nproj && ok; i++)
        ok = vf_printf(f, "%s\n", proj[i]) >= 0;
    vfs_commit(f, PROJ_FILE, ok);
}

static void add_proj(const char *name)
{
    if (find_proj(name) < 0 && nproj < NPROJ && *name)
        str_copy(proj[nproj++], name, sizeof proj[0]);
}

static bool parse_stamp(const char *s, time_t *t)
{
    int y, m, d, h, mi;
    if (sscanf(s, "%d-%d-%d %d:%d", &y, &m, &d, &h, &mi) != 5)
        return false;
    *t = date_make(y, m, d, h, mi, 0);
    return true;
}

/* totals from the log (today, this week from Monday, this month) */
static void totals(void)
{
    memset(today_s, 0, sizeof today_s);
    memset(week_s, 0, sizeof week_s);
    memset(month_s, 0, sizeof month_s);
    time_t now = local_now();
    int y, m, d, wd;
    date_split(now, &y, &m, &d, NULL, NULL, NULL, &wd);
    time_t day0 = date_make(y, m, d, 0, 0, 0);
    time_t week0 = day0 - (time_t)((wd + 6) % 7) * 86400;
    time_t month0 = date_make(y, m, 1, 0, 0, 0);
    vfile_t *f = vf_open(LOG_FILE, "r");
    char line[128];
    while (f && vf_gets(f, line, sizeof line) >= 0) {
        char *fl[3];
        if (str_split(line, ',', fl, 3) < 3)
            continue;
        time_t a, b;
        if (!parse_stamp(fl[0], &a) || !parse_stamp(fl[1], &b) || b < a)
            continue;
        int p = find_proj(fl[2]);
        if (p < 0) {
            add_proj(fl[2]);                 /* a project known only from the log */
            p = find_proj(fl[2]);
            if (p < 0)
                continue;
        }
        /* overlap with each period */
        if (b > day0)
            today_s[p] += (long)(b - (a > day0 ? a : day0));
        if (b > week0)
            week_s[p] += (long)(b - (a > week0 ? a : week0));
        if (b > month0)
            month_s[p] += (long)(b - (a > month0 ? a : month0));
    }
    if (f)
        vf_close(f);
}

static void load(void)
{
    nproj = 0;
    vfile_t *f = vf_open(PROJ_FILE, "r");
    char line[64];
    while (f && vf_gets(f, line, sizeof line) >= 0)
        add_proj(str_trim(line));
    if (f)
        vf_close(f);
    load_running();
    if (running[0])
        add_proj(running);
    totals();
    list.count = nproj;
    list_fix(&list);
}

static void stop(void)
{
    if (!running[0])
        return;
    time_t end = local_now();
    if (end - run_start >= 60) {             /* less than a minute is a slip of the finger */
        char a[20], b[20], t[8];
        fmt_date(a, sizeof a, run_start);
        fmt_time(t, sizeof t, run_start);
        str_cat(a, " ", sizeof a);
        str_cat(a, t, sizeof a);
        fmt_date(b, sizeof b, end);
        fmt_time(t, sizeof t, end);
        str_cat(b, " ", sizeof b);
        str_cat(b, t, sizeof b);
        vfs_entry_t e;
        bool fresh = vfs_stat(LOG_FILE, &e) != 0;
        vfile_t *f = vf_open(LOG_FILE, "a");
        if (f) {
            if (fresh)
                vf_printf(f, "start,end,project\n");
            vf_printf(f, "%s,%s,%s\n", a, b, running);
            vf_close(f);
        } else
            ui_message("Could not write the time log.");
    }
    running[0] = 0;
    save_running();
    totals();
}

static void start(const char *name)
{
    stop();
    str_copy(running, name, sizeof running);
    run_start = local_now();
    save_running();
}

static void fmt_hm(long s, char *out, size_t n)
{
    if (s <= 0)
        str_copy(out, "-", n);
    else
        snprintf(out, n, "%ld:%02ld", s / 3600, s / 60 % 60);
}

static long live(int p)
{
    return running[0] && !strcmp(proj[p], running) ? (long)(local_now() - run_start) : 0;
}

static void item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)ctx;
    char t[16], w[16], m[16];
    long l = live(i);
    fmt_hm(today_s[i] + l, t, sizeof t);
    fmt_hm(week_s[i] + l, w, sizeof w);
    fmt_hm(month_s[i] + l, m, sizeof m);
    bool on = l > 0 || (running[0] && !strcmp(proj[i], running));
    snprintf(out, (size_t)n, "%s %-34.34s %10s %10s %10s", on ? ">" : " ", proj[i], t, w, m);
    if (on && *attr == A_NORMAL)
        *attr = A_BRIGHT;
}

static void track_draw(void)
{
    int top = term_app_top();
    if (running[0]) {
        long s = (long)(local_now() - run_start);
        term_printf(1, top, A_BRIGHT, "Timing %s: %ld:%02ld:%02ld", running, s / 3600, s / 60 % 60, s % 60);
    } else
        term_puts(1, top, A_DIM, "Not timing anything.");
    term_printf(0, top + 2, A_DIM, "  %-34s %10s %10s %10s", "Project", "Today", "This week", "This month");
    list_draw(&list, 0, top + 3, TERM_COLS, term_app_rows() - 3, item, NULL);
    if (!nproj)
        term_puts(4, top + 4, A_DIM, "No projects yet. Ins adds one.");
    app_footer("Enter Start/stop|Ins New project|Del Remove|A Add time|^P Print report|Esc Back");
}

static void new_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (!s)
        return;
    char n[32];
    str_copy(n, s, sizeof n);
    for (char *c = n; *c; c++)
        if (*c == ',' || *c == '|')
            *c = ' ';                        /* the log is comma-separated */
    str_trim(n);
    if (!*n)
        return;
    add_proj(n);
    save_projects();
    list.count = nproj;
    list.sel = find_proj(n);
    list_fix(&list);
    app_redraw();
}

static void remove_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (!yes || list.sel < 0 || list.sel >= nproj)
        return;
    if (!strcmp(proj[list.sel], running))
        stop();
    memmove(proj[list.sel], proj[list.sel + 1], sizeof proj[0] * (size_t)(nproj - list.sel - 1));
    nproj--;
    save_projects();
    list.count = nproj;
    list_fix(&list);
    app_redraw();
}

/* "1:30" or "45" (minutes), ending now */
static void add_time_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (!s || !*s || list.sel < 0 || list.sel >= nproj)
        return;
    int h = 0, m = 0;
    if (strchr(s, ':') ? sscanf(s, "%d:%d", &h, &m) != 2 : sscanf(s, "%d", &m) != 1) {
        ui_message("Hours:minutes or minutes, for example 1:30 or 45.");
        return;
    }
    time_t end = local_now();
    char was[32];
    time_t was_start = run_start;
    str_copy(was, running, sizeof was);
    str_copy(running, proj[list.sel], sizeof running);
    run_start = end - (time_t)(h * 3600 + m * 60);
    stop();                                  /* writes the session */
    if (was[0]) {                            /* a session that was running carries on */
        str_copy(running, was, sizeof running);
        run_start = was_start;
        save_running();
    }
    app_redraw();
}

static void report(void)
{
    size_t cap, n = 0;
    char *buf = scratch(&cap);
    char d[16];
    fmt_date(d, sizeof d, local_now());
    n += (size_t)snprintf(buf + n, cap - n, "Time report, %s\n\n%-34s %10s %10s %10s\n", d, "Project", "Today",
                          "This week", "This month");
    long tt = 0, tw = 0, tm = 0;
    for (int i = 0; i < nproj && n + 100 < cap; i++) {
        char t[16], w[16], m[16];
        long l = live(i);
        fmt_hm(today_s[i] + l, t, sizeof t);
        fmt_hm(week_s[i] + l, w, sizeof w);
        fmt_hm(month_s[i] + l, m, sizeof m);
        tt += today_s[i] + l;
        tw += week_s[i] + l;
        tm += month_s[i] + l;
        n += (size_t)snprintf(buf + n, cap - n, "%-34.34s %10s %10s %10s\n", proj[i], t, w, m);
    }
    char t[16], w[16], m[16];
    fmt_hm(tt, t, sizeof t);
    fmt_hm(tw, w, sizeof w);
    fmt_hm(tm, m, sizeof m);
    n += (size_t)snprintf(buf + n, cap - n, "%-34s %10s %10s %10s\n", "Total", t, w, m);
    app_status(print_text("time report", buf, n) >= 0 ? "Printed" : "Printer not ready");
}

static void track_key(int key)
{
    if (list_key(&list, key)) {
        app_redraw();
        return;
    }
    switch (key) {
    case KEY_ESC: app_back(); return;
    case KEY_ENTER: case ' ':
        if (list.sel >= 0 && list.sel < nproj) {
            if (!strcmp(running, proj[list.sel]))
                stop();
            else
                start(proj[list.sel]);
        }
        break;
    case KEY_INSERT: case 'n': case 'N': ui_prompt("Project name", "", new_cb, NULL); return;
    case KEY_DELETE:
        if (list.sel >= 0 && list.sel < nproj)
            ui_confirm("Remove this project from the list? (its log stays)", remove_cb, NULL);
        return;
    case 'a': case 'A':
        if (list.sel >= 0 && list.sel < nproj)
            ui_prompt("Add time that ended now (H:MM or minutes)", "", add_time_cb, NULL);
        return;
    case KEY_CTRL_('p'): report(); return;
    case 's': case 'S': stop(); break;
    default: return;
    }
    app_redraw();
}

static void track_tick(void)
{
    static uint32_t last;
    if (running[0] && sys_ms() - last >= 1000) {
        last = sys_ms();
        app_redraw();
    }
}

static void track_enter(const char *arg)
{
    (void)arg;
    load();
}

const app_t app_track = {
    .id = "track", .title = "Time", .blurb = "Time tracker: hours per project, report",
    .enter = track_enter, .key = track_key, .draw = track_draw, .tick = track_tick,
};

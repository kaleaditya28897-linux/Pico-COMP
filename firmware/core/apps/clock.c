/* Clock: world clock, alarms, countdown timer, stopwatch and Pomodoro timer.
 * Alarms, the timer and Pomodoro run in the background and ring whatever app is in front (Enter or
 * Esc stops, S snoozes alarms for 9 minutes). Alarms are kept in /emmc/alarms.txt:
 *     07:30|1111100|on|Work          days Monday..Sunday */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/tz.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define ALARM_FILE HOME "/alarms.txt"
#define NALARMS 8
#define NCLOCKS 8

enum { T_WORLD, T_ALARMS, T_TIMER, T_STOPWATCH, T_POMODORO, T_COUNT };
static const char *const tab_names[] = {"World", "Alarms", "Timer", "Stopwatch", "Pomodoro"};

typedef struct {
    int hh, mm;
    uint8_t days;          /* bit 0 = Monday .. bit 6 = Sunday */
    bool on;
    char label[32];
} alarm_t;

static int tab;
static ui_list_t lst;

/* world */
static char clocks[NCLOCKS][24];
static int nclocks = -1;

/* alarms (background) */
static alarm_t alarms[NALARMS];
static int nalarms = -1;
static int last_alarm_minute = -1;   /* minute of the day already checked */
static time_t snooze_at;
static char snooze_label[32];

/* timer, stopwatch, pomodoro (background) */
static uint32_t timer_end, timer_left, timer_set = 5 * 60 * 1000;
static bool timer_running;
static uint32_t sw_start, sw_acc;
static bool sw_running;
static uint32_t laps[6];
static int nlaps;
enum { P_IDLE, P_WORK, P_BREAK };
static int pomo_state;
static uint32_t pomo_end;
static int pomo_done;

/* ringing */
static bool ringing;
static char ring_text[64];
static bool ring_is_alarm;
static uint32_t ring_last, ring_since;

/* ---------- storage ---------- */

static void load_alarms(void)
{
    nalarms = 0;
    vfile_t *f = vf_open(ALARM_FILE, "r");
    if (!f)
        return;
    char line[100];
    while (nalarms < NALARMS && vf_gets(f, line, sizeof line) >= 0) {
        char *fl[4];
        if (str_split(line, '|', fl, 4) < 4)
            continue;
        alarm_t *a = &alarms[nalarms];
        if (!parse_time(fl[0], &a->hh, &a->mm))
            continue;
        a->days = 0;
        for (int i = 0; i < 7 && fl[1][i]; i++)
            if (fl[1][i] == '1')
                a->days |= (uint8_t)(1 << i);
        a->on = !strcmp(fl[2], "on");
        str_copy(a->label, fl[3], sizeof a->label);
        nalarms++;
    }
    vf_close(f);
}

static void save_alarms(void)
{
    vfile_t *f = vfs_create(ALARM_FILE);
    if (!f)
        return;
    bool ok = true;
    for (int i = 0; i < nalarms && ok; i++) {
        char d[8];
        for (int k = 0; k < 7; k++)
            d[k] = alarms[i].days & (1 << k) ? '1' : '0';
        d[7] = 0;
        ok = vf_printf(f, "%02d:%02d|%s|%s|%s\n", alarms[i].hh, alarms[i].mm, d, alarms[i].on ? "on" : "off",
                       alarms[i].label) >= 0;
    }
    vfs_commit(f, ALARM_FILE, ok);
}

static void load_clocks(void)
{
    char b[256];
    str_copy(b, cfg_get("world_clocks", "London|New York|Tokyo|Sydney"), sizeof b);
    char *f[NCLOCKS];
    int n = str_split(b, '|', f, NCLOCKS);
    nclocks = 0;
    for (int i = 0; i < n; i++)
        if (tz_find(str_trim(f[i])))
            str_copy(clocks[nclocks++], f[i], sizeof clocks[0]);
}

static void save_clocks(void)
{
    char b[256] = "";
    for (int i = 0; i < nclocks; i++) {
        if (i)
            str_cat(b, "|", sizeof b);
        str_cat(b, clocks[i], sizeof b);
    }
    cfg_set("world_clocks", b);
}

/* ---------- ringing ---------- */

static void ring_cb(int choice, void *ctx);

static void ring(const char *text, bool alarm)
{
    str_copy(ring_text, text, sizeof ring_text);
    ring_is_alarm = alarm;
    ringing = true;
    ring_last = 0;
    ring_since = sys_ms();
    static const char *const a_items[] = {"Stop", "Snooze 9 minutes"};
    static const char *const t_items[] = {"Stop"};
    ui_choose(ring_text, alarm ? a_items : t_items, alarm ? 2 : 1, 0, ring_cb, NULL);
    app_wake();
}

static void ring_cb(int choice, void *ctx)
{
    (void)ctx;
    if (choice == 1 && ring_is_alarm) {
        snooze_at = sys_time() + 9 * 60;
        str_copy(snooze_label, ring_text, sizeof snooze_label);
        app_status("Snoozing for 9 minutes");
    }
    ringing = false;
}

static void fmt_dur(uint32_t ms, char *out, size_t n, bool tenths)
{
    uint32_t s = ms / 1000, h = s / 3600, m = s / 60 % 60;
    if (tenths)
        snprintf(out, n, h ? "%u:%02u:%02u.%u" : "%.0u%02u:%02u.%u", (unsigned)h, (unsigned)m, (unsigned)(s % 60),
                 (unsigned)(ms / 100 % 10));
    else if (h)
        snprintf(out, n, "%u:%02u:%02u", (unsigned)h, (unsigned)m, (unsigned)(s % 60));
    else
        snprintf(out, n, "%02u:%02u", (unsigned)m, (unsigned)(s % 60));
}

/* background: every tick, whichever app is in front */
static void clock_tick(void)
{
    uint32_t now_ms = sys_ms();
    if (ringing) {
        if (!ui_dialog_active())             /* the dialog went away (app switch): show it again */
            ring(ring_text, ring_is_alarm);
        if (now_ms - ring_last >= 1000) {
            ring_last = now_ms;
            for (int i = 0; i < 3; i++)
                sys_beep(2400, 80);
        }
        if (now_ms - ring_since > 10u * 60 * 1000)   /* give up after ten minutes */
            ringing = false;
    }
    if (nalarms < 0)
        load_alarms();
    time_t now = local_now();
    if (now > 86400) {
        int h, mi, wd;
        date_split(now, NULL, NULL, NULL, &h, &mi, NULL, &wd);
        int minute = h * 60 + mi;
        if (minute != last_alarm_minute) {
            bool first = last_alarm_minute < 0;
            last_alarm_minute = minute;
            int day = (wd + 6) % 7;          /* Monday = 0 */
            for (int i = 0; i < nalarms && !first; i++) {
                alarm_t *a = &alarms[i];
                if (!a->on || a->hh * 60 + a->mm != minute)
                    continue;
                if (a->days && !(a->days & (1 << day)))
                    continue;
                char t[64];
                snprintf(t, sizeof t, "%02d:%02d  %s", a->hh, a->mm, a->label[0] ? a->label : "Alarm");
                if (!a->days) {              /* a one-off alarm switches itself off */
                    a->on = false;
                    save_alarms();
                }
                ring(t, true);
            }
        }
        if (snooze_at && sys_time() >= snooze_at) {
            snooze_at = 0;
            ring(snooze_label, true);
        }
    }
    if (timer_running && (int32_t)(now_ms - timer_end) >= 0) {
        timer_running = false;
        timer_left = 0;
        ring("Timer finished", false);
    }
    if (pomo_state != P_IDLE && (int32_t)(now_ms - pomo_end) >= 0) {
        if (pomo_state == P_WORK) {
            pomo_done++;
            bool long_break = pomo_done % 4 == 0;
            pomo_state = P_BREAK;
            pomo_end = now_ms + (long_break ? 15u : 5u) * 60 * 1000;
            ring(long_break ? "Pomodoro done: take a 15 minute break" : "Pomodoro done: take a 5 minute break", false);
        } else {
            pomo_state = P_WORK;
            pomo_end = now_ms + 25u * 60 * 1000;
            ring("Break over: back to work (25 minutes)", false);
        }
    }
    if (app_front() && !strcmp(app_front()->id, "clock"))
        app_redraw();                        /* the seconds tick */
}

/* ---------- drawing ---------- */

static void big_text(int y, const char *s)
{
    /* double-spaced digits stand out on the 80x30 screen */
    char b[64];
    int k = 0;
    for (const char *p = s; *p && k < 60; p++) {
        b[k++] = *p;
        b[k++] = ' ';
    }
    b[k ? k - 1 : 0] = 0;
    ui_center(y, A_BRIGHT, b);
}

static void world_item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)attr;
    (void)ctx;
    const city_t *c = tz_find(clocks[i]);
    time_t utc = sys_time();
    int off = tz_offset(c, utc);
    int y, m, d, h, mi, wd;
    date_split(utc + (time_t)off * 60, &y, &m, &d, &h, &mi, NULL, &wd);
    int ly, lm, ld;
    date_split(local_now(), &ly, &lm, &ld, NULL, NULL, NULL, NULL);
    long diff = (long)(date_make(y, m, d, 0, 0, 0) - date_make(ly, lm, ld, 0, 0, 0)) / 86400;
    int rel = off - tz_local_offset(utc);
    snprintf(out, (size_t)n, "%-16s %02d:%02d  %.3s %2d %.3s %-9s UTC%c%02d:%02d%s   %+dh%s", c->name, h, mi,
             day_name(wd), d, month_name(m), diff > 0 ? "tomorrow" : diff < 0 ? "yesterday" : "", off < 0 ? '-' : '+',
             abs(off) / 60, abs(off) % 60, tz_is_dst(c, utc) ? " DST" : "    ", rel / 60, rel % 60 ? ":30" : "");
}

static void alarm_item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)ctx;
    alarm_t *a = &alarms[i];
    static const char dn[] = "MTWTFSS";
    char days[8];
    for (int k = 0; k < 7; k++)
        days[k] = a->days & (1 << k) ? dn[k] : '.';
    days[7] = 0;
    snprintf(out, (size_t)n, "%02d:%02d   %s   %-3s  %s", a->hh, a->mm, a->days ? days : "once   ", a->on ? "on" : "off",
             a->label);
    if (!a->on && *attr == A_NORMAL)
        *attr = A_DIM;
}

static void clock_draw(void)
{
    int top = term_app_top();
    /* tabs */
    int x = 2;
    for (int i = 0; i < T_COUNT; i++) {
        char t[24];
        snprintf(t, sizeof t, " %s ", tab_names[i]);
        term_puts(x, top, i == tab ? A_SELECT : A_DIM, t);
        x += (int)strlen(t) + 1;
    }
    time_t now = local_now();
    char b[64];
    int y = top + 2;
    switch (tab) {
    case T_WORLD:
        if (now > 86400) {
            int h, mi, s;
            date_split(now, NULL, NULL, NULL, &h, &mi, &s, NULL);
            snprintf(b, sizeof b, "%02d:%02d:%02d", h, mi, s);
            big_text(y, b);
            char d[40];
            int yy, mm, dd, wd;
            date_split(now, &yy, &mm, &dd, NULL, NULL, NULL, &wd);
            snprintf(d, sizeof d, "%s %d %s %d", day_name(wd), dd, month_name(mm), yy);
            ui_center(y + 1, A_NORMAL, d);
        } else
            ui_center(y, A_DIM, "The clock is not set: Settings > Date and Time.");
        lst.count = nclocks;
        list_draw(&lst, 2, y + 3, TERM_COLS - 4, term_app_bottom() - y - 3, world_item, NULL);
        app_footer("Tab Next|Ins Add city|Del Remove|Esc Back");
        break;
    case T_ALARMS:
        lst.count = nalarms;
        list_draw(&lst, 2, y, TERM_COLS - 4, term_app_bottom() - y, alarm_item, NULL);
        if (!nalarms)
            term_puts(4, y, A_DIM, "No alarms. Ins adds one.");
        if (snooze_at)
            term_puts(4, term_app_bottom(), A_DIM, "Snoozing...");
        app_footer("Ins New|Enter Time|Space On/off|D Days|L Label|Del Delete|Tab Next");
        break;
    case T_TIMER: {
        uint32_t left = timer_running ? timer_end - sys_ms() : timer_left ? timer_left : timer_set;
        fmt_dur(left + (timer_running ? 999 : 0), b, sizeof b, false);
        big_text(y + 4, b);
        ui_center(y + 6, A_DIM, timer_running ? "running" : timer_left ? "paused" : "");
        app_footer("Space Start/pause|S Set|R Reset|Tab Next|Esc Back");
        break;
    }
    case T_STOPWATCH: {
        uint32_t t = sw_acc + (sw_running ? sys_ms() - sw_start : 0);
        fmt_dur(t, b, sizeof b, true);
        big_text(y + 4, b);
        for (int i = 0; i < nlaps; i++) {
            char l[40], d[24];
            fmt_dur(laps[i], d, sizeof d, true);
            snprintf(l, sizeof l, "Lap %d   %s", i + 1, d);
            ui_center(y + 7 + i, A_NORMAL, l);
        }
        app_footer("Space Start/stop|L Lap|R Reset|Tab Next|Esc Back");
        break;
    }
    case T_POMODORO: {
        const char *st = pomo_state == P_WORK ? "Work" : pomo_state == P_BREAK ? "Break" : "Ready";
        fmt_dur(pomo_state == P_IDLE ? 25u * 60 * 1000 : pomo_end - sys_ms() + 999, b, sizeof b, false);
        big_text(y + 4, b);
        ui_center(y + 6, A_NORMAL, st);
        snprintf(b, sizeof b, "%d pomodoro%s done today", pomo_done, pomo_done == 1 ? "" : "s");
        ui_center(y + 8, A_DIM, b);
        ui_center(y + 10, A_DIM, "25 minutes of work, 5 minute breaks, 15 after every fourth.");
        app_footer("Space Start/stop|R Reset count|Tab Next|Esc Back");
        break;
    }
    }
}

/* ---------- keys ---------- */

static int edit_alarm;

static void city_cb(int i, void *ctx)
{
    (void)ctx;
    if (i < 0 || nclocks >= NCLOCKS)
        return;
    str_copy(clocks[nclocks++], tz_cities[i].name, sizeof clocks[0]);
    save_clocks();
    app_redraw();
}

static void alarm_time_cb(const char *s, void *ctx)
{
    (void)ctx;
    int h, m;
    if (!s)
        return;
    if (!parse_time(s, &h, &m)) {
        ui_message("Use HH:MM, for example 07:30.");
        return;
    }
    if (edit_alarm < 0) {
        if (nalarms >= NALARMS) {
            ui_message("There can be 8 alarms.");
            return;
        }
        edit_alarm = nalarms++;
        alarms[edit_alarm] = (alarm_t){.days = 0x1f, .on = true};
        lst.sel = edit_alarm;
    }
    alarms[edit_alarm].hh = h;
    alarms[edit_alarm].mm = m;
    alarms[edit_alarm].on = true;
    save_alarms();
    app_redraw();
}

static void days_cb(int i, void *ctx)
{
    (void)ctx;
    static const uint8_t masks[] = {0x1f, 0x60, 0x7f, 0};
    if (i < 0 || lst.sel < 0 || lst.sel >= nalarms)
        return;
    alarms[lst.sel].days = masks[i];
    save_alarms();
    app_redraw();
}

static void label_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (!s || lst.sel < 0 || lst.sel >= nalarms)
        return;
    str_copy(alarms[lst.sel].label, s, sizeof alarms[0].label);
    save_alarms();
    app_redraw();
}

static void timer_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (!s || !*s)
        return;
    /* "5" = 5 minutes, "1:30" = 1 min 30 s, "1:00:00" = an hour */
    int a = 0, b = -1, c = -1;
    int n = sscanf(s, "%d:%d:%d", &a, &b, &c);
    uint32_t sec = n == 1 ? (uint32_t)a * 60 : n == 2 ? (uint32_t)(a * 60 + b) : (uint32_t)(a * 3600 + b * 60 + c);
    if (n < 1 || sec == 0 || sec > 24 * 3600) {
        ui_message("Minutes, or M:SS, or H:MM:SS.");
        return;
    }
    timer_set = sec * 1000;
    timer_left = 0;
    timer_running = true;
    timer_end = sys_ms() + timer_set;
    app_redraw();
}

static void clock_key(int key)
{
    if (key == KEY_ESC) {
        app_back();
        return;
    }
    if (key == KEY_TAB || key == (KEY_TAB | KEY_SHIFT)) {
        tab = (tab + (key == KEY_TAB ? 1 : T_COUNT - 1)) % T_COUNT;
        lst.sel = 0;
        lst.top = 0;
        app_redraw();
        return;
    }
    if ((tab == T_WORLD || tab == T_ALARMS) && list_key(&lst, key)) {
        app_redraw();
        return;
    }
    uint32_t now = sys_ms();
    switch (tab) {
    case T_WORLD:
        if (key == KEY_INSERT || key == 'a') {
            static const char *names[80];
            for (int i = 0; i < tz_ncities && i < 80; i++)
                names[i] = tz_cities[i].name;
            ui_choose("Add a city", names, tz_ncities, 0, city_cb, NULL);
        } else if (key == KEY_DELETE && lst.sel >= 0 && lst.sel < nclocks) {
            memmove(clocks[lst.sel], clocks[lst.sel + 1], sizeof clocks[0] * (size_t)(nclocks - lst.sel - 1));
            nclocks--;
            save_clocks();
        }
        break;
    case T_ALARMS: {
        alarm_t *a = lst.sel >= 0 && lst.sel < nalarms ? &alarms[lst.sel] : NULL;
        if (key == KEY_INSERT || key == 'n') {
            edit_alarm = -1;
            ui_prompt("Alarm time (HH:MM)", "07:00", alarm_time_cb, NULL);
        } else if (key == KEY_ENTER && a) {
            char t[8];
            snprintf(t, sizeof t, "%02d:%02d", a->hh, a->mm);
            edit_alarm = lst.sel;
            ui_prompt("Alarm time (HH:MM)", t, alarm_time_cb, NULL);
        } else if (key == ' ' && a) {
            a->on = !a->on;
            save_alarms();
        } else if ((key == 'd' || key == 'D') && a) {
            static const char *const opts[] = {"Monday to Friday", "Weekends", "Every day", "Once"};
            ui_choose("Repeat", opts, 4, 0, days_cb, NULL);
        } else if ((key == 'l' || key == 'L') && a) {
            ui_prompt("Label", a->label, label_cb, NULL);
        } else if (key == KEY_DELETE && a) {
            memmove(a, a + 1, sizeof *a * (size_t)(nalarms - lst.sel - 1));
            nalarms--;
            save_alarms();
            list_fix(&lst);
        }
        break;
    }
    case T_TIMER:
        if (key == ' ') {
            if (timer_running) {
                timer_left = timer_end - now;
                timer_running = false;
            } else {
                timer_end = now + (timer_left ? timer_left : timer_set);
                timer_running = true;
            }
        } else if (key == 's' || key == 'S' || key == KEY_ENTER) {
            char t[16];
            fmt_dur(timer_set, t, sizeof t, false);
            ui_prompt("Timer (minutes, M:SS or H:MM:SS)", t, timer_cb, NULL);
        } else if (key == 'r' || key == 'R') {
            timer_running = false;
            timer_left = 0;
        }
        break;
    case T_STOPWATCH:
        if (key == ' ') {
            if (sw_running)
                sw_acc += now - sw_start;
            else
                sw_start = now;
            sw_running = !sw_running;
        } else if ((key == 'l' || key == 'L') && sw_running) {
            if (nlaps == 6)
                memmove(laps, laps + 1, sizeof laps[0] * 5), nlaps--;
            laps[nlaps++] = sw_acc + now - sw_start;
        } else if (key == 'r' || key == 'R') {
            sw_running = false;
            sw_acc = 0;
            nlaps = 0;
        }
        break;
    case T_POMODORO:
        if (key == ' ') {
            if (pomo_state == P_IDLE) {
                pomo_state = P_WORK;
                pomo_end = now + 25u * 60 * 1000;
            } else
                pomo_state = P_IDLE;
        } else if (key == 'r' || key == 'R')
            pomo_done = 0;
        break;
    }
    app_redraw();
}

static void clock_enter(const char *arg)
{
    if (nclocks < 0)
        load_clocks();
    if (nalarms < 0)
        load_alarms();
    if (arg && !strcmp(arg, "alarms"))
        tab = T_ALARMS;
    else if (arg && !strcmp(arg, "pomodoro"))
        tab = T_POMODORO;
}

const app_t app_clock = {
    .id = "clock", .title = "Clock", .blurb = "World clock, alarms, timer, stopwatch, Pomodoro",
    .enter = clock_enter, .key = clock_key, .draw = clock_draw, .tick = clock_tick, .background = true,
};

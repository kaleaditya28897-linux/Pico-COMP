/* The main loop: app switching, global hotkeys, status and hotkey bars, dialogs, standby and
 * low-battery handling (see app.h). */
#include <stdio.h>
#include <string.h>

#include "comp/app.h"
#include "comp/mem.h"
#include "comp/hotkeys.h"
#include "comp/keys.h"
#include "comp/net.h"
#include "comp/services.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"

#define HISTORY 8
#define TICK_MS 100

static const app_t *front;
static const app_t *history[HISTORY];
static int nhistory;
static bool need_redraw = true;
static char footer[160];
static char status_msg[80];
static uint32_t status_until;
static uint32_t last_tick, last_key, last_bar;
static bool standby;
static bool quit;
static int low_batt_stage;          /* 0 ok, 1 warned, 2 saved + powering off */

const app_t *app_find(const char *id)
{
    for (int i = 0; i < app_count; i++)
        if (!strcmp(app_list[i]->id, id))
            return app_list[i];
    return NULL;
}

const app_t *app_front(void) { return front; }
void app_redraw(void) { need_redraw = true; }
bool app_quit_requested(void) { return quit; }
void app_request_quit(void) { quit = true; }

void app_footer(const char *keys)
{
    str_copy(footer, keys ? keys : "", sizeof footer);
    need_redraw = true;
}

void app_status(const char *msg)
{
    str_copy(status_msg, msg, sizeof status_msg);
    status_until = sys_ms() + 3000;
}

/* Instant resume: the program in front is kept in the settings ("resume_app", written with
 * them at standby, low battery and power off), and "Start in: where I left off" opens it again at
 * the next start. The programs keep their own place (last document, sheet, note). Sync and the USB
 * drive are not resumed: they would open the device to a network or a computer unasked. */
static void remember_front(void)
{
    const char *id = front->id;
    if (!strcmp(id, "sync") || !strcmp(id, "usbdrive") || !strcmp(id, "help"))
        id = "menu";
    cfg_set("resume_app", id);
}

static void switch_to(const app_t *a, const char *arg, bool remember)
{
    if (!a)
        return;
    if (front && front != a) {
        if (front->leave)
            front->leave();
        if (remember) {
            if (nhistory == HISTORY) {
                memmove(history, history + 1, sizeof history[0] * (HISTORY - 1));
                nhistory--;
            }
            history[nhistory++] = front;
        }
    }
    if (front != a) {
        ui_dialog_reset();               /* their callbacks belong to the old app */
        app_mem_reset();
    }
    front = a;
    remember_front();
    footer[0] = 0;
    term_cursor(-1, -1);
    if (a->enter)
        a->enter(arg);
    need_redraw = true;
}

void app_open(const char *id, const char *arg) { switch_to(app_find(id), arg, true); }

void app_back(void)
{
    const app_t *prev = nhistory ? history[--nhistory] : app_find("menu");
    if (prev == front)
        prev = app_find("menu");
    switch_to(prev, NULL, false);
}

/* only the app in front holds unsaved work: the others saved it in leave() */
void app_save_all(void)
{
    if (front && front->save)
        front->save();
    cfg_save();
}

/* ---- bars ---- */

static void draw_status(void)
{
    int w = TERM_COLS;
    term_fill(0, 0, w, 1, ' ', A_BAR);
    char left[64];
    snprintf(left, sizeof left, " %s", front ? front->title : "");
    term_puts(0, 0, A_BAR, left);

    char right[80] = "";
    time_t now = local_now();
    if (now > 86400) {
        int y, mo, d, h, mi, wd;
        date_split(now, &y, &mo, &d, &h, &mi, NULL, &wd);
        snprintf(right, sizeof right, "%.3s %d %.3s  %02d:%02d", day_name(wd), d, month_name(mo), h, mi);
    }
    wifi_state_t ws = wifi_state();
    const char *wifi = ws == WIFI_CONNECTED ? "WiFi" : ws == WIFI_CONNECTING ? "WiFi.." : "";
    battery_t b = sys_battery();
    char batt[24] = "";
    if (b.percent >= 0)
        snprintf(batt, sizeof batt, "%s%d%%", b.charging ? "+" : "", b.percent);
    char all[128];
    snprintf(all, sizeof all, "%s  %s  %s ", wifi, batt, right);
    int n = (int)strlen(all);
    term_puts(w - n, 0, A_BAR, all);

    if (status_msg[0] && sys_ms() < status_until) {
        int x = (int)strlen(left) + 3;
        term_putsn(x, 0, ATTR(15, 9), status_msg, w - n - x - 1);
    } else
        status_msg[0] = 0;
}

static void draw_footer(void)
{
    int y = term_rows() - 1;
    term_fill(0, y, TERM_COLS, 1, ' ', A_BAR);
    /* "F1 Help|F2 Save": key in A_BARKEY, label in A_BAR */
    int x = 0;
    const char *p = footer;
    while (*p && x < TERM_COLS) {
        const char *end = strchr(p, '|');
        int len = end ? (int)(end - p) : (int)strlen(p);
        const char *sp = memchr(p, ' ', (size_t)len);
        int klen = sp ? (int)(sp - p) : len;
        term_put(x++, y, ' ', A_BAR);
        x += term_putsn(x, y, A_BARKEY, p, klen);
        if (sp)
            x += term_putsn(x, y, A_BAR, sp, len - klen);
        x++;
        p += len + (end ? 1 : 0);
    }
}

static void redraw(void)
{
    term_clear(A_NORMAL);
    term_cursor(-1, -1);
    if (front && front->draw)
        front->draw();
    draw_status();
    draw_footer();
    ui_dialog_draw();
    need_redraw = false;
}

/* ---- power ---- */

static void enter_standby(void)
{
    if (standby)
        return;
    app_save_all();
    sys_display_power(false);
    standby = true;
}

static void leave_standby(void)
{
    if (!standby)
        return;
    sys_display_power(true);
    standby = false;
    need_redraw = true;
}

/* an alarm or message wants attention: screen on, idle timer restarted */
void app_wake(void)
{
    leave_standby();
    last_key = sys_ms();
}

static void check_battery(void)
{
    battery_t b = sys_battery();
    if (b.percent < 0 || b.usb_present) {
        low_batt_stage = 0;
        return;
    }
    if (b.percent <= 5 && low_batt_stage == 0) {
        low_batt_stage = 1;
        app_save_all();
        sys_beep(1200, 120);
        ui_message("Battery low (5%). Everything has been saved. Plug in USB-C to charge.");
    } else if (b.percent <= 2 && low_batt_stage < 2) {
        low_batt_stage = 2;
        app_save_all();
        ui_message("Battery empty: saved everything, switching off.");
        redraw();
        sys_power_off();
    }
}

static const scheme_t schemes[] = {SCHEME_AMBER, SCHEME_GREEN, SCHEME_PAPER};
static const char *const scheme_names[] = {"amber", "green", "paper"};

static void apply_scheme(int i)
{
    i = (i % 3 + 3) % 3;
    cfg_set_int("scheme", i);
    sys_display_scheme(schemes[i]);
}

static bool global_key(int key)
{
    if (key == KEY_POWER) {
        enter_standby();
        return true;
    }
    for (int i = 0; i < hotkey_count; i++) {
        if (hotkeys[i].key != key)
            continue;
        switch (hotkeys[i].action) {
        case HK_APP:
        case HK_HELP_APP:
            if (ui_dialog_active())
                return true;             /* finish the dialog first */
            if (!front || strcmp(front->id, hotkeys[i].arg))
                app_open(hotkeys[i].arg, NULL);
            break;
        case HK_SCHEME:
            apply_scheme(cfg_get_int("scheme", 0) + 1);
            app_status(scheme_names[cfg_get_int("scheme", 0)]);
            need_redraw = true;
            break;
        case HK_STANDBY:
            enter_standby();
            break;
        }
        return true;
    }
    return false;
}

void comp_init(void)
{
    ui_dialog_reset();
    front = NULL;
    nhistory = 0;
    standby = false;
    quit = false;
    low_batt_stage = 0;
    status_msg[0] = 0;
    need_redraw = true;
    cfg_load();
    apply_scheme(cfg_get_int("scheme", 0));
    char start[24];
    str_copy(start, cfg_get("start_app", "last"), sizeof start);
    if (!strcmp(start, "last")) {
        /* forgotten until the program is up again, so one that cannot start is not retried */
        str_copy(start, cfg_get("resume_app", "menu"), sizeof start);
        cfg_set("resume_app", "menu");
        cfg_save();
    }
    switch_to(app_find(start) ? app_find(start) : app_find("menu"), NULL, false);
    last_tick = last_key = sys_ms();
}

void comp_step(void)
{
    uint32_t now = sys_ms();
    int key = sys_key();
    net_poll();
    if (key) {
        last_key = now;
        if (standby) {
            leave_standby();
            if (key == KEY_POWER)
                key = 0;
        }
        if (key && !global_key(key)) {
            int k = key & ~KEY_FN;      /* Fn combinations not claimed above reach the app plainly */
            if (ui_dialog_active())
                ui_dialog_key(k);
            else if (front && front->key)
                front->key(k);
        }
    }
    bool polling = false;                /* background network apps keep going in standby too */
    for (int i = 0; i < app_count; i++) {
        const app_t *a = app_list[i];
        if (a->poll && ((a == front && !standby) || a->background)) {
            a->poll();
            polling = true;
        }
    }
    if (now - last_tick >= TICK_MS) {
        last_tick = now;
        for (int i = 0; i < app_count; i++) {
            const app_t *a = app_list[i];
            if (a->tick && (a == front || a->background))
                a->tick();
        }
        check_battery();
        net_idle_tick();
        int idle_min = cfg_get_int("standby_min", 5);
        if (!standby && idle_min > 0 && now - last_key > (uint32_t)idle_min * 60000u)
            enter_standby();
    }
    if (standby) {
        sys_sleep_until_event(1000);
        return;
    }
    if (need_redraw)
        redraw();
    else {
        if (now - last_bar >= 1000 || status_msg[0]) {
            last_bar = now;
            draw_status();
        }
        if (ui_dialog_active())
            ui_dialog_draw();
    }
    if (!key)
        sys_sleep_until_event(polling ? 5 : TICK_MS);   /* network apps: keep data moving */
}

/* Settings: clock, display, Wi-Fi, printer, power, about. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/net.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/tz.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "comp/version.h"

typedef enum {
    S_DATE, S_TIME, S_TZ, S_SCHEME, S_STANDBY, S_BEEP, S_WIFI, S_NTP, S_PRINTER, S_BAUD, S_PAGE, S_LABEL, S_START,
    S_OWNER, S_STORAGE, S_BATTERY, S_ABOUT, S_UPDATE, S_NETUPDATE, S_OFF, S_COUNT
} item_t;

static const char *const labels[S_COUNT] = {
    "Date", "Time", "Time zone (UTC offset)", "Colours", "Screen off after", "Beeps", "Wi-Fi network",
    "Set the clock from the internet", "Printer", "Serial printer speed", "Page size (lines x columns)",
    "Label size (lines x columns)",
    "Start in", "Owner name", "Storage", "Battery", "About", "Update firmware (USB drive mode)",
    "Update the network chip (USB-C port 2)", "Switch off",
};

static ui_list_t list = {.count = S_COUNT};
static wifi_ap_t aps[16];
static int naps;
static char ap_names[16][48];
static const char *ap_items[16];
static char join_ssid[33];

static const char *const schemes[] = {"Amber on black", "Green on black", "Black on paper"};
static const char *const standby_items[] = {"1 minute", "2 minutes", "5 minutes", "10 minutes", "30 minutes", "Never"};
static const int standby_min[] = {1, 2, 5, 10, 30, 0};
static const char *const printers[] = {"Serial port (JST-SH)", "USB printer", "File (/emmc/print)"};
static const char *const printer_ids[] = {"serial", "usb", "file"};
static const char *const bauds[] = {"9600", "19200", "38400", "57600", "115200"};
static const char *const starts[] = {"Where I left off", "Menu", "Write", "To-do", "Calendar"};
static const char *const start_ids[] = {"last", "menu", "write", "todo", "cal"};
static int index_of(const char *const *ids, int n, const char *v);

static void value(item_t i, char *out, size_t n)
{
    time_t now = local_now();
    out[0] = 0;
    switch (i) {
    case S_DATE: if (now > 86400) fmt_date(out, n, now); else str_copy(out, "not set", n); break;
    case S_TIME: if (now > 86400) fmt_time(out, n, now); else str_copy(out, "not set", n); break;
    case S_TZ: {
        int m = tz_local_offset(sys_time());
        const char *home = cfg_get("home_city", "");
        snprintf(out, n, "%s%s%c%02d:%02d%s", tz_find(home) ? home : "", tz_find(home) ? " (" : "", m < 0 ? '-' : '+',
                 abs(m) / 60, abs(m) % 60, tz_find(home) ? ")" : "");
        break;
    }
    case S_SCHEME: str_copy(out, schemes[cfg_get_int("scheme", 0) % 3], n); break;
    case S_STANDBY: {
        int m = cfg_get_int("standby_min", 5);
        if (m)
            snprintf(out, n, "%d min", m);
        else
            str_copy(out, "never", n);
        break;
    }
    case S_BEEP: str_copy(out, cfg_get_int("beep", 1) ? "on" : "off", n); break;
    case S_WIFI: {
        const char *ssid = cfg_get("wifi_ssid", "");
        wifi_state_t st = wifi_state();
        snprintf(out, n, "%s%s%s", *ssid ? ssid : "none", st == WIFI_CONNECTED ? "  " : "",
                 st == WIFI_CONNECTED ? wifi_ip() : st == WIFI_CONNECTING ? "  connecting" : "");
        break;
    }
    case S_NTP: str_copy(out, cfg_get_int("ntp", 1) ? "yes" : "no", n); break;
    case S_PRINTER: str_copy(out, cfg_get("printer", "serial"), n); break;
    case S_BAUD: snprintf(out, n, "%d", cfg_get_int("print_baud", 9600)); break;
    case S_PAGE: snprintf(out, n, "%d x %d", cfg_get_int("print_lines", 66), cfg_get_int("print_cols", 80)); break;
    case S_LABEL: snprintf(out, n, "%d x %d", cfg_get_int("label_lines", 6), cfg_get_int("label_cols", 34)); break;
    case S_START: str_copy(out, starts[index_of(start_ids, COUNT(start_ids), cfg_get("start_app", "last"))], n); break;
    case S_OWNER: str_copy(out, cfg_get("owner", ""), n); break;
    case S_STORAGE: {
        long long e = vfs_free("/emmc"), s = sys_sd_present() ? vfs_free("/sd") : -1;
        char a[24] = "?", b[24] = "no card";
        if (e >= 0)
            snprintf(a, sizeof a, "%lld MB", e / 1048576);
        if (s >= 0)
            snprintf(b, sizeof b, "%lld MB", s / 1048576);
        snprintf(out, n, "eMMC %s free, SD %s", a, b);
        break;
    }
    case S_BATTERY: {
        battery_t b = sys_battery();
        if (b.percent < 0)
            str_copy(out, "unknown", n);
        else
            snprintf(out, n, "%d%%  %d.%02d V  %s%d mA%s", b.percent, b.millivolts / 1000, b.millivolts % 1000 / 10,
                     b.charge_ma > 0 ? "+" : "", b.charge_ma, b.charging ? "  charging" : "");
        break;
    }
    case S_ABOUT: snprintf(out, n, "Pico-COMP %s", COMP_VERSION); break;
    case S_NETUPDATE: snprintf(out, n, "%s", sys_net_outdated() ? "NEEDED" : ""); break;
    default: break;
    }
}

static void item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)attr;
    (void)ctx;
    char v[64];
    value((item_t)i, v, sizeof v);
    snprintf(out, (size_t)n, "%-34s %s", labels[i], v);
}

/* ---- editors ---- */

static void set_date_cb(const char *s, void *ctx)
{
    (void)ctx;
    int y, m, d, h = 12, mi = 0;
    if (!s || !parse_date(s, &y, &m, &d)) {
        if (s)
            ui_message("Use YYYY-MM-DD, for example 2026-12-03.");
        return;
    }
    time_t now = local_now();
    if (now > 86400)
        date_split(now, NULL, NULL, NULL, &h, &mi, NULL, NULL);
    sys_set_time(date_make(y, m, d, h, mi, 0) - (time_t)tz_local_offset(sys_time()) * 60);
    app_redraw();
}

static void set_time_cb(const char *s, void *ctx)
{
    (void)ctx;
    int h, mi, y = 2026, m = 1, d = 1;
    if (!s || !parse_time(s, &h, &mi)) {
        if (s)
            ui_message("Use HH:MM (24 hours), for example 14:05.");
        return;
    }
    time_t now = local_now();
    if (now > 86400)
        date_split(now, &y, &m, &d, NULL, NULL, NULL, NULL);
    sys_set_time(date_make(y, m, d, h, mi, 0) - (time_t)tz_local_offset(sys_time()) * 60);
    app_redraw();
}

static void set_tz_cb(const char *s, void *ctx)
{
    (void)ctx;
    int h = 0, m = 0;
    char sign = '+';
    if (!s)
        return;
    if (sscanf(s, " %c%d:%d", &sign, &h, &m) < 2 || (sign != '+' && sign != '-') || h > 14 || m > 59) {
        ui_message("Use +HH:MM or -HH:MM, for example +05:30.");
        return;
    }
    cfg_set_int("tz_minutes", (sign == '-' ? -1 : 1) * (h * 60 + m));
    cfg_set("home_city", "");
    app_redraw();
}

/* the time zone list: a fixed offset, or a city (daylight saving follows automatically) */
static const char *tz_items[80];
static void tz_cb(int i, void *ctx)
{
    (void)ctx;
    if (i < 0)
        return;
    if (i == 0) {
        int m = cfg_get_int("tz_minutes", 0);
        char v[16];
        snprintf(v, sizeof v, "%c%02d:%02d", m < 0 ? '-' : '+', abs(m) / 60, abs(m) % 60);
        ui_prompt("UTC offset (+HH:MM)", v, set_tz_cb, NULL);
        return;
    }
    cfg_set("home_city", tz_cities[i - 1].name);
    app_redraw();
}

static void choose_tz(void)
{
    tz_items[0] = "Fixed UTC offset...";
    int sel = 0;
    const char *home = cfg_get("home_city", "");
    for (int i = 0; i < tz_ncities && i < 79; i++) {
        tz_items[i + 1] = tz_cities[i].name;
        if (str_iequal(home, tz_cities[i].name))
            sel = i + 1;
    }
    ui_choose("Time zone: your city (summer time is automatic)", tz_items, tz_ncities + 1, sel, tz_cb, NULL);
}

static void scheme_cb(int i, void *ctx)
{
    (void)ctx;
    if (i < 0)
        return;
    cfg_set_int("scheme", i);
    sys_display_scheme((scheme_t)i);
    app_redraw();
}

static void standby_cb(int i, void *ctx) { (void)ctx; if (i >= 0) cfg_set_int("standby_min", standby_min[i]); }
static void printer_cb(int i, void *ctx) { (void)ctx; if (i >= 0) cfg_set("printer", printer_ids[i]); }
static void baud_cb(int i, void *ctx) { (void)ctx; if (i >= 0) cfg_set("print_baud", bauds[i]); }
static void start_cb(int i, void *ctx) { (void)ctx; if (i >= 0) cfg_set("start_app", start_ids[i]); }
static void owner_cb(const char *s, void *ctx) { (void)ctx; if (s) cfg_set("owner", s); }

static void page_cb(const char *s, void *ctx)
{
    (void)ctx;
    int l, c;
    if (s && sscanf(s, "%d x %d", &l, &c) == 2 && l >= 10 && l <= 200 && c >= 20 && c <= 200) {
        cfg_set_int("print_lines", l);
        cfg_set_int("print_cols", c);
    } else if (s)
        ui_message("Use lines x columns, for example 66 x 80.");
}

static void label_cb(const char *s, void *ctx)
{
    (void)ctx;
    int l, c;
    if (s && sscanf(s, "%d x %d", &l, &c) == 2 && l >= 3 && l <= 40 && c >= 10 && c <= 200) {
        cfg_set_int("label_lines", l);
        cfg_set_int("label_cols", c);
    } else if (s)
        ui_message("Use lines x columns from the top of one label to the next, for example 6 x 34.");
}

static void wifi_pass_cb(const char *pass, void *ctx)
{
    (void)ctx;
    if (!pass)
        return;
    cfg_set("wifi_ssid", join_ssid);
    cfg_set("wifi_pass", pass);
    cfg_save();
    wifi_connect(join_ssid, pass);
    app_status("Connecting...");
    app_redraw();
}

static void wifi_pick_cb(int i, void *ctx)
{
    (void)ctx;
    if (i < 0)
        return;
    if (i == naps) {
        cfg_set("wifi_ssid", "");
        wifi_enable(false);
        app_redraw();
        return;
    }
    str_copy(join_ssid, aps[i].ssid, sizeof join_ssid);
    if (aps[i].secure)
        ui_password("Wi-Fi password", wifi_pass_cb, NULL);
    else
        wifi_pass_cb("", NULL);
}

static void choose_wifi(void)
{
    wifi_enable(true);
    naps = wifi_scan(aps, 15);
    if (naps < 0) {
        app_status("Scanning... press Enter again");
        return;
    }
    for (int i = 0; i < naps; i++) {
        int bars = aps[i].rssi > -55 ? 4 : aps[i].rssi > -67 ? 3 : aps[i].rssi > -78 ? 2 : 1;
        snprintf(ap_names[i], sizeof ap_names[i], "%-32s %.*s%s", aps[i].ssid, bars, "||||", aps[i].secure ? "  locked" : "");
        ap_items[i] = ap_names[i];
    }
    str_copy(ap_names[naps], "(Forget Wi-Fi and switch the radio off)", sizeof ap_names[0]);
    ap_items[naps] = ap_names[naps];
    ui_choose("Wi-Fi networks", ap_items, naps + 1, 0, wifi_pick_cb, NULL);
}

static void off_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (!yes)
        return;
    app_save_all();
    sys_power_off();
}

static void netupdate_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (!yes)
        return;
    sys_net_update();
    ui_message("The network chip is now a USB drive on USB-C port 2 (the right one). Copy comp_net.uf2 onto "
               "it. When the copy has finished, switch the Pico-COMP off and on again. Wi-Fi and the keyboard "
               "are unavailable until then.");
}

static void update_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (!yes)
        return;
    app_save_all();
    sys_reboot(true);
}

static int index_of(const char *const *ids, int n, const char *v)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(ids[i], v))
            return i;
    return 0;
}

static void activate(item_t i)
{
    char v[64];
    switch (i) {
    case S_DATE: value(i, v, sizeof v); ui_prompt("Date (YYYY-MM-DD)", local_now() > 86400 ? v : "", set_date_cb, NULL); break;
    case S_TIME: value(i, v, sizeof v); ui_prompt("Time (HH:MM)", local_now() > 86400 ? v : "", set_time_cb, NULL); break;
    case S_TZ: choose_tz(); break;
    case S_SCHEME: ui_choose("Colours", schemes, 3, cfg_get_int("scheme", 0) % 3, scheme_cb, NULL); break;
    case S_STANDBY: ui_choose("Screen off after", standby_items, COUNT(standby_items), 2, standby_cb, NULL); break;
    case S_BEEP: cfg_set_int("beep", !cfg_get_int("beep", 1)); break;
    case S_WIFI: choose_wifi(); break;
    case S_NTP: cfg_set_int("ntp", !cfg_get_int("ntp", 1)); break;
    case S_PRINTER:
        ui_choose("Printer", printers, 3, index_of(printer_ids, 3, cfg_get("printer", "serial")), printer_cb, NULL);
        break;
    case S_BAUD: ui_choose("Serial printer speed", bauds, COUNT(bauds), 0, baud_cb, NULL); break;
    case S_PAGE: value(i, v, sizeof v); ui_prompt("Page (lines x columns)", v, page_cb, NULL); break;
    case S_LABEL: value(i, v, sizeof v); ui_prompt("Label (lines x columns, top to top)", v, label_cb, NULL); break;
    case S_START: ui_choose("Start in", starts, COUNT(starts), index_of(start_ids, COUNT(start_ids), cfg_get("start_app", "last")), start_cb, NULL); break;
    case S_OWNER: ui_prompt("Owner name", cfg_get("owner", ""), owner_cb, NULL); break;
    case S_ABOUT:
        ui_message("Pico-COMP " COMP_VERSION "\nA text-only portable in the spirit of the TRS-80 Model 100.\n"
                   "Two RP2350 microcontrollers, 64 GB eMMC, Wi-Fi.\n(c) 2026 Aditya Kale. GPL-3.0.");
        break;
    case S_NETUPDATE:
        ui_confirm("Restart the network chip as a USB drive on USB-C port 2 for its firmware update? The "
                   "keyboard stops working until it restarts.", netupdate_cb, NULL);
        break;
    case S_UPDATE:
        ui_confirm("Restart as a USB drive for a firmware update? Copy comp_ui.uf2 onto it.", update_cb, NULL);
        break;
    case S_OFF: ui_confirm("Switch off? Press the power button for a second to switch on.", off_cb, NULL); break;
    default: break;
    }
    app_redraw();
}

static void settings_draw(void)
{
    list_draw(&list, 0, term_app_top() + 1, TERM_COLS, term_app_rows() - 1, item, NULL);
    app_footer("Enter Change|Esc Back");
}

static void settings_key(int key)
{
    if (list_key(&list, key))
        app_redraw();
    else if (key == KEY_ENTER)
        activate((item_t)list.sel);
    else if (key == KEY_ESC) {
        cfg_save();
        app_back();
    }
}

static void settings_leave(void) { cfg_save(); }
static void settings_tick(void)
{
    static uint32_t last;
    if (sys_ms() - last > 1000) {           /* live clock / battery / Wi-Fi values */
        last = sys_ms();
        app_redraw();
    }
}

const app_t app_settings = {
    .id = "settings", .title = "Settings", .blurb = "Clock, colours, Wi-Fi, printer, power",
    .key = settings_key, .draw = settings_draw, .leave = settings_leave, .tick = settings_tick,
};

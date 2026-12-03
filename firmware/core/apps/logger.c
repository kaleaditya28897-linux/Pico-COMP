/* Logger: records sensor readings from the expansion header to a CSV file, in the background.
 * Sources: I2C sensors (BME280/BMP280, SHT3x), the four inputs (level and pulses counted per
 * interval), and numbers arriving as text lines on the serial port (an Arduino, a GPS, a meter).
 * Files: /emmc/logs/log-YYYY-MM-DD-HHMM.csv, one row per sample: time,channel,channel,... */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/sensors.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define NCH 16
#define HIST 72

static const int intervals[] = {1, 5, 10, 30, 60, 300, 900, 3600};
static const char *const interval_names[] = {"1 second", "5 seconds", "10 seconds", "30 seconds",
                                             "1 minute", "5 minutes", "15 minutes", "1 hour"};
#define NINT 8

static sensor_t sens[SENS_MAX];
static int nsens = -1;
static channel_t ch[NCH];
static int nch;
static float hist[NCH][HIST];
static int nhist;
static double mins[NCH], maxs[NCH];
static int sel;

static bool logging;
static char log_path[VFS_PATH_MAX];
static long rows_logged;
static uint32_t next_ms, trig_ms;
static bool triggered;
static uint32_t last_counts[4];
static char serial_line[128];
static int serial_len;
static double serial_vals[4];
static int nserial;

static int interval_s(void) { return intervals[cfg_get_int("log_interval", 2) % NINT]; }
static bool use_serial(void) { return cfg_get_int("log_serial", 0) != 0; }
static bool use_inputs(void) { return cfg_get_int("log_inputs", 1) != 0; }

/* the numbers in a line of text: "T=21.5 H=40" or "21.5,40" give 21.5 and 40 */
static int numbers_in(const char *s, double *out, int max)
{
    int n = 0;
    while (*s && n < max) {
        if (isdigit((unsigned char)*s) || ((*s == '-' || *s == '.') && isdigit((unsigned char)s[1]))) {
            char *end;
            out[n++] = strtod(s, &end);
            s = end;
        } else
            s++;
    }
    return n;
}

static void poll_serial(void)
{
    char b[64];
    int n;
    while ((n = sys_serial_read(b, sizeof b)) > 0)
        for (int i = 0; i < n; i++) {
            if (b[i] == '\n' || b[i] == '\r') {
                if (serial_len) {
                    serial_line[serial_len] = 0;
                    nserial = numbers_in(serial_line, serial_vals, 4);
                    serial_len = 0;
                }
            } else if (serial_len < (int)sizeof serial_line - 1)
                serial_line[serial_len++] = b[i];
        }
}

static void collect(void)
{
    channel_t c[NCH];
    int n = sensors_read(sens, nsens, c, NCH);
    if (use_inputs())
        for (int p = 0; p < 4 && n + 2 <= NCH; p++) {
            uint32_t cnt = sys_exp_count(p);
            snprintf(c[n].name, sizeof c[n].name, "in%d", p);
            c[n].value = sys_exp_input(p);
            c[n++].ok = true;
            snprintf(c[n].name, sizeof c[n].name, "pulses%d", p);
            c[n].value = cnt - last_counts[p];
            c[n++].ok = true;
            last_counts[p] = cnt;
        }
    if (use_serial())
        for (int i = 0; i < nserial && n < NCH; i++) {
            snprintf(c[n].name, sizeof c[n].name, "serial%d", i + 1);
            c[n].value = serial_vals[i];
            c[n++].ok = true;
        }
    bool layout_changed = n != nch;
    for (int i = 0; i < n && !layout_changed; i++)
        layout_changed = strcmp(c[i].name, ch[i].name) != 0;
    if (layout_changed) {
        nhist = 0;
        for (int i = 0; i < NCH; i++) {
            mins[i] = INFINITY;
            maxs[i] = -INFINITY;
        }
    }
    memcpy(ch, c, sizeof c[0] * (size_t)n);
    nch = n;
    /* history for the graph */
    if (nhist == HIST) {
        for (int i = 0; i < nch; i++)
            memmove(hist[i], hist[i] + 1, sizeof hist[0][0] * (HIST - 1));
        nhist--;
    }
    for (int i = 0; i < nch; i++) {
        hist[i][nhist] = (float)ch[i].value;
        if (ch[i].ok) {
            mins[i] = MIN(mins[i], ch[i].value);
            maxs[i] = MAX(maxs[i], ch[i].value);
        }
    }
    nhist++;
}

static void write_row(void)
{
    vfs_entry_t e;
    bool fresh = vfs_stat(log_path, &e) != 0;
    vfile_t *f = vf_open(log_path, "a");
    if (!f) {
        logging = false;
        ui_message("Logging stopped: could not write the file.");
        return;
    }
    if (fresh) {
        vf_printf(f, "time");
        for (int i = 0; i < nch; i++)
            vf_printf(f, ",%s", ch[i].name);
        vf_printf(f, "\n");
    }
    char d[16], t[8];
    time_t now = local_now();
    int s;
    date_split(now, NULL, NULL, NULL, NULL, NULL, &s, NULL);
    fmt_date(d, sizeof d, now);
    fmt_time(t, sizeof t, now);
    vf_printf(f, "%s %s:%02d", d, t, s);
    for (int i = 0; i < nch; i++)
        vf_printf(f, ch[i].ok ? ",%.6g" : ",", ch[i].value);
    bool ok = vf_printf(f, "\n") >= 0;
    if (vf_close(f) != 0 || !ok) {
        logging = false;
        ui_message("Logging stopped: could not write the file (card full?).");
        return;
    }
    rows_logged++;
}

/* background: sample on time whether or not the Logger is in front */
static void logger_tick(void)
{
    if (nsens < 0) {
        /* never opened since start-up: carry on a log that was running before a power-off */
        const char *was = cfg_get("log_running", "");
        if (!*was)
            return;
        str_copy(log_path, was, sizeof log_path);
        nsens = sensors_probe(sens, SENS_MAX);
        logging = true;
        next_ms = sys_ms();
        if (use_serial())
            sys_serial_open(cfg_get_int("baud", 9600));
    }
    if (use_serial())
        poll_serial();
    uint32_t now = sys_ms();
    if (!triggered && (int32_t)(now - next_ms) >= 0) {
        sensors_trigger(sens, nsens);
        triggered = true;
        trig_ms = now;
        next_ms = now + (uint32_t)interval_s() * 1000u;
    }
    if (triggered && now - trig_ms >= 50) {  /* conversions take about 10-40 ms */
        triggered = false;
        collect();
        if (logging)
            write_row();
        if (app_front() && !strcmp(app_front()->id, "logger"))
            app_redraw();
    }
}

static void start_logging(void)
{
    char d[16], t[8], name[48];
    time_t now = local_now();
    fmt_date(d, sizeof d, now);
    fmt_time(t, sizeof t, now);
    t[2] = t[3];
    t[3] = t[4];
    t[4] = 0;
    snprintf(name, sizeof name, "log-%s-%s.csv", d, t);
    vfs_join(log_path, sizeof log_path, vfs_app_dir("logs"), name);
    rows_logged = 0;
    logging = true;
    next_ms = sys_ms();                      /* first row straight away */
    cfg_set("log_running", log_path);
}

static void stop_logging(void)
{
    logging = false;
    cfg_set("log_running", "");
    char m[120];
    snprintf(m, sizeof m, "Saved %ld rows to %s.", rows_logged, vfs_basename(log_path));
    ui_message(m);
}

static void logger_draw(void)
{
    int top = term_app_top();
    if (logging)
        term_printf(1, top, A_BRIGHT, "Logging every %s to %s: %ld rows", interval_names[cfg_get_int("log_interval", 2) % NINT],
                    vfs_basename(log_path), rows_logged);
    else
        term_printf(1, top, A_DIM, "Not logging. Every %s when started.", interval_names[cfg_get_int("log_interval", 2) % NINT]);
    if (!nch) {
        term_puts(3, top + 2, A_NORMAL, "Nothing to read yet.");
        term_puts(3, top + 4, A_DIM, "Connect a BME280, BMP280 or SHT3x to the I2C pins of the expansion header,");
        term_puts(3, top + 5, A_DIM, "or turn on the inputs or the serial source with F6.");
    }
    term_printf(1, top + 2, A_DIM, "  %-16s %12s %12s %12s", nch ? "Channel" : "", nch ? "Now" : "", nch ? "Min" : "",
                nch ? "Max" : "");
    for (int i = 0; i < nch; i++) {
        uint8_t a = i == sel ? A_SELECT : A_NORMAL;
        char now[16] = "-", mn[16] = "", mx[16] = "";
        if (ch[i].ok)
            snprintf(now, sizeof now, "%.2f", ch[i].value);
        if (maxs[i] >= mins[i]) {
            snprintf(mn, sizeof mn, "%.2f", mins[i]);
            snprintf(mx, sizeof mx, "%.2f", maxs[i]);
        }
        char row[80];
        snprintf(row, sizeof row, "  %-16s %12s %12s %12s ", ch[i].name, now, mn, mx);
        term_puts(1, top + 3 + i, a, row);
    }
    /* graph of the selected channel: the last samples, scaled to its range */
    int gh = term_app_bottom() - (top + 4 + nch) - 1;
    if (nch && nhist > 1 && gh >= 4) {
        if (gh > 12)
            gh = 12;
        int gy = term_app_bottom() - gh;
        float lo = hist[sel][0], hi = lo;
        for (int i = 0; i < nhist; i++) {
            lo = MIN(lo, hist[sel][i]);
            hi = MAX(hi, hist[sel][i]);
        }
        if (hi - lo < 1e-6f)
            hi = lo + 1;
        term_printf(0, gy - 1, A_DIM, "%-8.2f", (double)hi);
        term_printf(0, gy + gh - 1, A_DIM, "%-8.2f", (double)lo);
        for (int i = 0; i < nhist; i++) {
            int h = (int)((hist[sel][i] - lo) / (hi - lo) * (float)(gh - 1) + 0.5f);
            for (int r = 0; r <= h; r++)
                term_put(8 + i, gy + gh - 1 - r, r == h ? 0xDC : 0xB3, r == h ? A_BRIGHT : A_FAINT);
        }
    }
    app_footer(logging ? "Enter Stop|Up/Dn Channel|F5 Interval|F6 Sources|Esc Back (keeps logging)"
                       : "Enter Start logging|Up/Dn Channel|F5 Interval|F6 Sources|F7 Find sensors|Esc Back");
}

static void interval_cb(int i, void *ctx)
{
    (void)ctx;
    if (i >= 0) {
        cfg_set_int("log_interval", i);
        next_ms = sys_ms();
    }
}

static void sources_cb(int i, void *ctx)
{
    (void)ctx;
    if (i == 0)
        cfg_set_int("log_inputs", !use_inputs());
    else if (i == 1) {
        cfg_set_int("log_serial", !use_serial());
        if (use_serial())
            sys_serial_open(cfg_get_int("baud", 9600));
    }
    nhist = 0;
}

static void probe(void)
{
    nsens = sensors_probe(sens, SENS_MAX);
    nch = 0;
    nhist = 0;
    next_ms = sys_ms();
    char m[64];
    snprintf(m, sizeof m, "%d sensor%s found", nsens, nsens == 1 ? "" : "s");
    app_status(m);
}

static void logger_key(int key)
{
    switch (key) {
    case KEY_ESC: app_back(); return;
    case KEY_UP: if (sel > 0) sel--; break;
    case KEY_DOWN: if (sel < nch - 1) sel++; break;
    case KEY_ENTER:
        if (logging)
            stop_logging();
        else
            start_logging();
        break;
    case KEY_F5:
        ui_choose("Sample every", interval_names, NINT, cfg_get_int("log_interval", 2) % NINT, interval_cb, NULL);
        return;
    case KEY_F6: {
        static char a[40], b[48];
        static const char *items[2] = {a, b};
        snprintf(a, sizeof a, "Inputs 0-3: %s", use_inputs() ? "on" : "off");
        snprintf(b, sizeof b, "Numbers from the serial port: %s", use_serial() ? "on" : "off");
        ui_choose("Sources (Enter switches)", items, 2, 0, sources_cb, NULL);
        return;
    }
    case KEY_F7: probe(); break;
    default: return;
    }
    app_redraw();
}

static void logger_enter(const char *arg)
{
    (void)arg;
    if (nsens < 0) {
        probe();
        if (use_serial())
            sys_serial_open(cfg_get_int("baud", 9600));
    }
}

const app_t app_logger = {
    .id = "logger", .title = "Logger", .blurb = "Record sensors on the expansion header to CSV",
    .enter = logger_enter, .key = logger_key, .draw = logger_draw, .tick = logger_tick, .background = true,
};

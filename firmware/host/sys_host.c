/* sys.h for the host simulator: clock, key queue, simulated battery, printer capture. */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <termios.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "comp/keys.h"
#include "host.h"

static char root[512] = "sim-data";
static int keyq[1024];
static int kq_head, kq_tail;
static int batt_pct = 80;
static bool batt_usb;
static bool display_on = true;
static scheme_t scheme;
static bool fake_clock;
static unsigned long long fake_ms = 1000;
static long long time_offset;
static char *printed;
static size_t printed_len, printed_cap;
static int beeps;
static int serial_open;

void host_init(const char *r)
{
    if (r)
        snprintf(root, sizeof root, "%s", r);
    char p[600];
    snprintf(p, sizeof p, "mkdir -p '%s/emmc' '%s/sd'", root, root);
    if (system(p) != 0)
        fprintf(stderr, "cannot create %s\n", root);
}

const char *host_root(void) { return root; }

void host_push_key(int key)
{
    int next = (kq_tail + 1) % (int)(sizeof keyq / sizeof keyq[0]);
    if (next != kq_head) {
        keyq[kq_tail] = key;
        kq_tail = next;
    }
}

void host_push_text(const char *s)
{
    for (; *s; s++)
        host_push_key(*s == '\n' ? KEY_ENTER : (unsigned char)*s);
}

int host_keys_pending(void) { return (kq_tail - kq_head + 1024) % 1024; }

void host_set_battery(int percent, bool usb)
{
    batt_pct = percent;
    batt_usb = usb;
}

void host_set_fake_clock(bool on) { fake_clock = on; }
void host_advance_ms(unsigned ms) { fake_ms += ms; }
bool host_display_on(void) { return display_on; }
scheme_t host_scheme(void) { return scheme; }
int host_beeps(void) { return beeps; }

const char *host_printed(size_t *len)
{
    if (len)
        *len = printed_len;
    return printed ? printed : "";
}

void host_clear_printed(void) { printed_len = 0; if (printed) printed[0] = 0; }

/* ---- sys.h ---- */

uint32_t sys_ms(void)
{
    if (fake_clock)
        return (uint32_t)fake_ms;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull);
}

time_t sys_time(void)
{
    if (fake_clock)
        return (time_t)(1796256000LL + (long long)(fake_ms / 1000) + time_offset);  /* 2026-12-03 */
    return (time_t)(time(NULL) + time_offset);
}

void sys_set_time(time_t t)
{
    if (fake_clock)
        time_offset = (long long)t - (1796256000LL + (long long)(fake_ms / 1000));
    else
        time_offset = (long long)t - (long long)time(NULL);
}

void sys_sleep_until_event(uint32_t max_ms)
{
    if (fake_clock || host_keys_pending())
        return;
    usleep((useconds_t)(max_ms > 20 ? 20 : max_ms) * 1000);
}

int sys_key(void)
{
    if (kq_head == kq_tail)
        return 0;
    int k = keyq[kq_head];
    kq_head = (kq_head + 1) % (int)(sizeof keyq / sizeof keyq[0]);
    return k;
}

void sys_beep(int freq_hz, int ms)
{
    (void)ms;
    if (freq_hz > 0)
        beeps++;
}

void sys_display_scheme(scheme_t s) { scheme = s; }
void sys_display_power(bool on) { display_on = on; }

battery_t sys_battery(void)
{
    battery_t b = {.millivolts = 6000 + batt_pct * 24, .percent = batt_pct, .charging = batt_usb && batt_pct < 100,
                   .usb_present = batt_usb, .charge_ma = batt_usb ? 1000 : -350};
    return b;
}

void sys_power_off(void) { sys_log("power off (ship mode)"); }
void sys_reboot(bool usb) { sys_log("reboot%s", usb ? " to USB boot" : ""); }
bool sys_sd_present(void) { return true; }

int sys_print(prn_port_t port, const void *data, size_t len)
{
    (void)port;
    if (printed_len + len + 1 > printed_cap) {
        printed_cap = (printed_len + len + 1) * 2;
        printed = realloc(printed, printed_cap);
    }
    memcpy(printed + printed_len, data, len);
    printed_len += len;
    printed[printed_len] = 0;
    return (int)len;
}

/* serial: a real port (comp_sim --serial /dev/ttyUSB0), or two buffers that tests drive */
static unsigned char ser_in[65536], ser_out[65536];
static size_t ser_in_head, ser_in_len, ser_out_len;
static int ser_fd = -1;
static char ser_path[256];

void host_serial_device(const char *path) { snprintf(ser_path, sizeof ser_path, "%s", path ? path : ""); }

int sys_serial_open(int baud)
{
    serial_open = 1;
    if (ser_path[0] && ser_fd < 0) {
        ser_fd = open(ser_path, O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (ser_fd < 0)
            return -1;
        struct termios tio;
        tcgetattr(ser_fd, &tio);
        cfmakeraw(&tio);
        speed_t sp = baud >= 115200 ? B115200 : baud >= 57600 ? B57600 : baud >= 38400 ? B38400 : baud >= 19200 ? B19200
                   : baud >= 9600 ? B9600 : baud >= 4800 ? B4800 : B2400;
        cfsetispeed(&tio, sp);
        cfsetospeed(&tio, sp);
        tcsetattr(ser_fd, TCSANOW, &tio);
    }
    return 0;
}

int sys_serial_read(void *buf, size_t len)
{
    if (!serial_open)
        return -1;
    if (ser_fd >= 0) {
        ssize_t n = read(ser_fd, buf, len);
        return n < 0 ? 0 : (int)n;
    }
    size_t n = ser_in_len - ser_in_head < len ? ser_in_len - ser_in_head : len;
    memcpy(buf, ser_in + ser_in_head, n);
    ser_in_head += n;
    if (ser_in_head == ser_in_len)
        ser_in_head = ser_in_len = 0;
    return (int)n;
}

int sys_serial_write(const void *buf, size_t len)
{
    if (!serial_open)
        return -1;
    if (ser_fd >= 0)
        return (int)write(ser_fd, buf, len);
    size_t n = sizeof ser_out - ser_out_len < len ? sizeof ser_out - ser_out_len : len;
    memcpy(ser_out + ser_out_len, buf, n);
    ser_out_len += n;
    return (int)len;
}

void sys_serial_close(void)
{
    serial_open = 0;
    if (ser_fd >= 0)
        close(ser_fd);
    ser_fd = -1;
}

void host_serial_inject(const void *data, size_t n)
{
    if (ser_in_len + n > sizeof ser_in)
        n = sizeof ser_in - ser_in_len;
    memcpy(ser_in + ser_in_len, data, n);
    ser_in_len += n;
}

size_t host_serial_take(void *buf, size_t n)
{
    size_t k = ser_out_len < n ? ser_out_len : n;
    memcpy(buf, ser_out, k);
    memmove(ser_out, ser_out + k, ser_out_len - k);
    ser_out_len -= k;
    return k;
}

void sys_log(const char *fmt, ...)
{
    static FILE *log;
    if (!log) {
        char p[600];
        snprintf(p, sizeof p, "%s/sim.log", root);
        log = fopen(p, "a");
        if (!log)
            return;
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(log, fmt, ap);
    va_end(ap);
    fputc('\n', log);
    fflush(log);
}

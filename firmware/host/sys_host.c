/* sys.h for the host simulator: clock, key queue, simulated battery, printer capture. */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <termios.h>
#include <fcntl.h>
#include <sys/random.h>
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
void sys_net_update(void) { sys_log("NET MCU: USB update mode"); }
bool sys_net_outdated(void) { return false; }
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

/* ---- expansion header: a fake BME280 at 0x76 (the datasheet's worked example) and SHT31 at 0x44 ---- */
static int exp_level[4] = {1, 1, 1, 1};
static uint32_t exp_counts[4];
static bool sensors_present = true;
static uint8_t bme_reg;

void host_set_input(int pin, int level, uint32_t count)
{
    if (pin >= 0 && pin < 4) {
        exp_level[pin] = level;
        exp_counts[pin] = count;
    }
}

void host_sensors(bool present) { sensors_present = present; }

static uint8_t crc8_sht(const uint8_t *p, int n)
{
    uint8_t crc = 0xFF;
    for (int i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = crc & 0x80 ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
    return crc;
}

int sys_exp_i2c(uint8_t addr, const uint8_t *w, size_t wn, uint8_t *r, size_t rn)
{
    if (!sensors_present)
        return -1;
    if (addr == 0x76) {
        static uint8_t regs[256];
        static bool init;
        if (!init) {
            init = true;
            regs[0xD0] = 0x60;
            /* BME280 datasheet example calibration (T1..T3, P1..P9) */
            const int cal[] = {27504, 26435, -1000, 36477, -10685, 3024, 2855, 140, -7, 15500, -14600, 6000};
            for (int i = 0; i < 12; i++) {
                regs[0x88 + 2 * i] = (uint8_t)(cal[i] & 0xFF);
                regs[0x89 + 2 * i] = (uint8_t)((cal[i] >> 8) & 0xFF);
            }
            regs[0xA1] = 75;                                   /* H1 */
            regs[0xE1] = 362 & 0xFF; regs[0xE2] = 362 >> 8;    /* H2 */
            regs[0xE3] = 0;                                    /* H3 */
            regs[0xE4] = 313 >> 4; regs[0xE5] = (313 & 0xF) | (50 & 0xF) << 4; regs[0xE6] = 50 >> 4;   /* H4, H5 */
            regs[0xE7] = 30;                                   /* H6 */
            /* raw readings: adc_P = 415148, adc_T = 519888 (example), adc_H = 30000 */
            uint32_t P = 415148, T = 519888, H = 30000;
            regs[0xF7] = (uint8_t)(P >> 12); regs[0xF8] = (uint8_t)(P >> 4); regs[0xF9] = (uint8_t)(P << 4);
            regs[0xFA] = (uint8_t)(T >> 12); regs[0xFB] = (uint8_t)(T >> 4); regs[0xFC] = (uint8_t)(T << 4);
            regs[0xFD] = (uint8_t)(H >> 8); regs[0xFE] = (uint8_t)H;
        }
        if (wn >= 1)
            bme_reg = w[0];
        if (wn == 2)
            regs[w[0]] = w[1];
        for (size_t i = 0; i < rn; i++)
            r[i] = regs[(uint8_t)(bme_reg + i)];
        return 0;
    }
    if (addr == 0x44) {
        if (rn == 3) {                                         /* status */
            r[0] = r[1] = 0;
            r[2] = crc8_sht(r, 2);
        } else if (rn == 6) {                                  /* 21.50 C, 45.00 %RH */
            uint16_t t = 24903, h = 29491;
            r[0] = (uint8_t)(t >> 8); r[1] = (uint8_t)t; r[2] = crc8_sht(r, 2);
            r[3] = (uint8_t)(h >> 8); r[4] = (uint8_t)h; r[5] = crc8_sht(r + 3, 2);
        }
        return 0;
    }
    return -1;
}

int sys_exp_input(int pin) { return pin >= 0 && pin < 4 ? exp_level[pin] : 1; }
uint32_t sys_exp_count(int pin) { return pin >= 0 && pin < 4 ? exp_counts[pin] : 0; }

/* USB drive mode: the simulator has no USB device side */
static bool usb_pc;
void host_usb_pc(bool connected) { usb_pc = connected; }
static usbdrive_t usb_state = USBDRIVE_OFF;
bool sys_usb_drive_start(void)
{
    if (!usb_pc)
        return false;
    usb_state = USBDRIVE_IDLE;
    return true;
}
void sys_usb_drive_stop(void) { usb_state = USBDRIVE_OFF; }
usbdrive_t sys_usb_drive_state(void) { return usb_state; }
void host_usb_eject(void) { if (usb_state != USBDRIVE_OFF) usb_state = USBDRIVE_EJECTED; }

void sys_random(void *buf, size_t n)
{
    uint8_t *b = buf;
    while (n) {
        ssize_t r = getrandom(b, n, 0);
        if (r <= 0)
            continue;
        b += r;
        n -= (size_t)r;
    }
}

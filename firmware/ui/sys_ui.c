/* sys.h on the UI MCU (RP2350B). */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "blockdev.h"
#include "comp/keys.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "drivers/usb.h"
#include "dvi_text.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "hardware/pwm.h"
#include "hardware/uart.h"
#include "hardware/watchdog.h"
#include "pico/aon_timer.h"
#include "pico/bootrom.h"
#include "pico/rand.h"
#include "pico/stdlib.h"
#include "pins.h"
#include "platform_ui.h"

extern const blockdev_t emmc_dev, sd_dev;

/* ---------- keys ---------- */

static int keyq[64];
static unsigned kq_head, kq_tail;

void ui_push_key(int key)
{
    unsigned next = (kq_head + 1) % 64;
    if (next != kq_tail) {
        keyq[kq_head] = key;
        kq_head = next;
    }
}

static volatile bool power_pressed;
static uint32_t power_last;

static void poll_power_key(void)
{
    /* the interrupt latches a press (even a short one during standby's sleep); 300 ms lockout
     * against contact bounce */
    if (power_pressed) {
        power_pressed = false;
        if (sys_ms() - power_last > 300)
            ui_push_key(KEY_POWER);
        power_last = sys_ms();
    }
}

int sys_key(void)
{
    platform_poll();
    if (kq_tail == kq_head)
        return 0;
    int k = keyq[kq_tail];
    kq_tail = (kq_tail + 1) % 64;
    return k;
}

/* ---------- time ---------- */

uint32_t sys_ms(void) { return to_ms_since_boot(get_absolute_time()); }

time_t sys_time(void)
{
    struct timespec ts;
    if (!aon_timer_is_running() || !aon_timer_get_time(&ts))
        return 0;
    return ts.tv_sec < 1700000000 ? 0 : ts.tv_sec;      /* never set since power-up */
}

void sys_set_time(time_t t)
{
    struct timespec ts = {.tv_sec = t, .tv_nsec = 0};
    if (aon_timer_is_running())
        aon_timer_set_time(&ts);
    else
        aon_timer_start(&ts);
}

void ui_set_time_from_net(uint32_t unix_time)
{
    time_t now = sys_time();
    if (!now || (time_t)unix_time - now > 2 || now - (time_t)unix_time > 2)
        sys_set_time((time_t)unix_time);
}

void sys_sleep_until_event(uint32_t max_ms)
{
    /* the link and USB interrupts send an event, so a key wakes us at once */
    best_effort_wfe_or_timeout(make_timeout_time_ms(max_ms));
}

/* ---------- sound ---------- */

static alarm_id_t beep_alarm;

static int64_t beep_off(alarm_id_t id, void *ctx)
{
    (void)id;
    (void)ctx;
    pwm_set_enabled(pwm_gpio_to_slice_num(UI_PIN_BUZZER), false);
    gpio_put(UI_PIN_BUZZER, 0);
    gpio_set_function(UI_PIN_BUZZER, GPIO_FUNC_SIO);
    beep_alarm = 0;
    return 0;
}

void sys_beep(int freq_hz, int ms)
{
    if (beep_alarm) {
        cancel_alarm(beep_alarm);
        beep_alarm = 0;
    }
    if (freq_hz <= 0 || ms <= 0) {
        beep_off(0, NULL);
        return;
    }
    uint slice = pwm_gpio_to_slice_num(UI_PIN_BUZZER);
    uint32_t count_hz = 1000000;                     /* 1 MHz counter */
    uint32_t wrap = count_hz / (uint32_t)freq_hz - 1;
    if (wrap > 65535)
        wrap = 65535;
    pwm_config c = pwm_get_default_config();
    pwm_config_set_clkdiv(&c, (float)clock_get_hz(clk_sys) / (float)count_hz);
    pwm_config_set_wrap(&c, (uint16_t)wrap);
    pwm_init(slice, &c, false);
    pwm_set_gpio_level(UI_PIN_BUZZER, (uint16_t)(wrap / 2));
    gpio_set_function(UI_PIN_BUZZER, GPIO_FUNC_PWM);
    pwm_set_enabled(slice, true);
    beep_alarm = add_alarm_in_ms((uint32_t)ms, beep_off, NULL, true);
}

/* ---------- display ---------- */

void sys_display_scheme(scheme_t s)
{
    dvi_set_scheme(s == SCHEME_GREEN ? DVI_SCHEME_GREEN : s == SCHEME_PAPER ? DVI_SCHEME_PAPER : DVI_SCHEME_AMBER);
}

void sys_display_power(bool on)
{
    if (on) {
        gpio_put(UI_PIN_PANEL_EN, 1);
        dvi_enable(true);
    } else {
        dvi_enable(false);
        gpio_put(UI_PIN_PANEL_EN, 0);
    }
}

/* ---------- power ---------- */

static battery_t battery = {.percent = -1};

void ui_set_battery(const link_battery_t *b)
{
    battery.millivolts = b->millivolts;
    battery.percent = b->percent == 255 ? -1 : b->percent;
    battery.charging = (b->flags & LINK_BAT_CHARGING) != 0;
    battery.usb_present = (b->flags & LINK_BAT_USB) != 0;
    battery.charge_ma = b->charge_ma;
}

battery_t sys_battery(void) { return battery; }

void sys_power_off(void)
{
    sys_log("power off");
    vfs_fatfs_unmount(VOL_EMMC);                     /* flushes everything */
    vfs_fatfs_unmount(VOL_SD);
    sys_display_power(false);
    for (int i = 0; i < 3; i++) {                    /* the NET MCU puts the charger in ship mode */
        link_send(MSG_POWER_OFF, NULL, 0);
        sleep_ms(200);
    }
    /* still here: USB power keeps the system up. Wait for the power key to come back. */
    while (gpio_get(UI_PIN_PWR_KEY))
        sleep_ms(50);
    watchdog_reboot(0, 0, 0);
    for (;;)
        __wfi();
}

void sys_net_update(void) { link_send(MSG_NET_UPDATE, NULL, 0); }

bool sys_net_outdated(void) { return link_net_outdated(); }

void sys_reboot(bool to_usb_boot)
{
    vfs_fatfs_unmount(VOL_EMMC);
    vfs_fatfs_unmount(VOL_SD);
    if (to_usb_boot)
        rom_reset_usb_boot_extra(-1, 0, false);
    watchdog_reboot(0, 0, 0);
    for (;;)
        __wfi();
}

/* ---------- storage ---------- */

static bool sd_was_present;
static bool drive_mode;

bool sys_sd_present(void) { return sd_dev.present() && vfs_mounted("/sd"); }

void storage_init(void)
{
    vfs_fatfs_attach(VOL_EMMC, &emmc_dev);
    vfs_fatfs_attach(VOL_SD, &sd_dev);
    if (vfs_fatfs_mount(VOL_EMMC, true) != 0)
        sys_log("storage: the internal eMMC is not available");
    sd_was_present = sd_dev.present();
    if (sd_was_present)
        vfs_fatfs_mount(VOL_SD, false);
}

static void poll_card(void)
{
    static uint32_t last;
    uint32_t now = sys_ms();
    if (drive_mode || now - last < 250)
        return;
    last = now;
    bool in = sd_dev.present();
    if (in == sd_was_present)
        return;
    sd_was_present = in;
    if (in) {
        sleep_ms(50);                                /* let the contacts settle */
        vfs_fatfs_mount(VOL_SD, false);
    } else
        vfs_fatfs_unmount(VOL_SD);
}

bool sys_usb_drive_start(void)
{
    if (drive_mode)
        return true;
    vfs_fatfs_unmount(VOL_EMMC);
    vfs_fatfs_unmount(VOL_SD);
    if (!usb_drive(true)) {
        vfs_fatfs_mount(VOL_EMMC, false);
        if (sd_dev.present())
            vfs_fatfs_mount(VOL_SD, false);
        return false;
    }
    drive_mode = true;
    return true;
}

void sys_usb_drive_stop(void)
{
    if (!drive_mode)
        return;
    usb_drive(false);
    drive_mode = false;
    vfs_fatfs_mount(VOL_EMMC, false);
    sd_was_present = sd_dev.present();
    if (sd_was_present)
        vfs_fatfs_mount(VOL_SD, false);
}

usbdrive_t sys_usb_drive_state(void)
{
    if (!drive_mode)
        return USBDRIVE_OFF;
    return usb_drive_ejected() ? USBDRIVE_EJECTED : usb_drive_busy() ? USBDRIVE_BUSY : USBDRIVE_IDLE;
}

/* ---------- printer and serial port: UART1 on GPIO4-7 with RTS/CTS ---------- */

#define SER uart1
static uint8_t ser_rx[4096];
static volatile uint32_t ser_head, ser_tail;
static bool ser_open;
static int ser_baud;

static void __not_in_flash_func(on_serial)(void)
{
    while (uart_is_readable(SER)) {
        uint8_t c = (uint8_t)uart_get_hw(SER)->dr;
        uint32_t next = (ser_head + 1) % sizeof ser_rx;
        if (next != ser_tail) {
            ser_rx[ser_head] = c;
            ser_head = next;
        }
    }
    __sev();
}

static void uart1_setup(int baud)
{
    if (ser_open && baud == ser_baud)
        return;
    uart_init(SER, (uint)baud);
    gpio_set_function(UI_PIN_PRN_TX, UART_FUNCSEL_NUM(SER, UI_PIN_PRN_TX));
    gpio_set_function(UI_PIN_PRN_RX, UART_FUNCSEL_NUM(SER, UI_PIN_PRN_RX));
    gpio_set_function(UI_PIN_PRN_CTS, UART_FUNCSEL_NUM(SER, UI_PIN_PRN_CTS));
    gpio_set_function(UI_PIN_PRN_RTS, UART_FUNCSEL_NUM(SER, UI_PIN_PRN_RTS));
    gpio_pull_down(UI_PIN_PRN_CTS);                  /* nothing on CTS = clear to send */
    gpio_pull_up(UI_PIN_PRN_RX);
    uart_set_hw_flow(SER, true, true);
    uart_set_fifo_enabled(SER, true);
    irq_set_exclusive_handler(UART1_IRQ, on_serial);
    irq_set_enabled(UART1_IRQ, true);
    uart_set_irq_enables(SER, true, false);
    ser_open = true;
    ser_baud = baud;
}

int sys_serial_open(int baud)
{
    uart1_setup(baud);
    ser_head = ser_tail = 0;
    return 0;
}

int sys_serial_read(void *buf, size_t len)
{
    if (!ser_open)
        return -1;
    uint8_t *b = buf;
    size_t n = 0;
    while (n < len && ser_tail != ser_head) {
        b[n++] = ser_rx[ser_tail];
        ser_tail = (ser_tail + 1) % sizeof ser_rx;
    }
    return (int)n;
}

static int uart1_write(const void *buf, size_t len)
{
    /* what fits in the FIFO now, so a printer holding CTS can never hang the system */
    const uint8_t *b = buf;
    size_t n = 0;
    uint32_t t0 = sys_ms();
    while (n < len && sys_ms() - t0 < 50) {
        if (uart_is_writable(SER))
            uart_get_hw(SER)->dr = b[n++];
        else
            tight_loop_contents();
    }
    return (int)n;
}

int sys_serial_write(const void *buf, size_t len)
{
    if (!ser_open)
        return -1;
    return uart1_write(buf, len);
}

void sys_serial_close(void)
{
    if (!ser_open)
        return;
    uart_set_irq_enables(SER, false, false);
    irq_set_enabled(UART1_IRQ, false);
    uart_deinit(SER);
    ser_open = false;
}

int sys_print(prn_port_t port, const void *data, size_t len)
{
    if (port == PRN_USB)
        return usb_print(data, len);
    if (port != PRN_SERIAL)
        return -1;
    uart1_setup(ser_open ? ser_baud : cfg_get_int("printer_baud", 9600));
    return uart1_write(data, len);
}

/* ---------- expansion header ---------- */

static volatile uint32_t pulse_count[4];
static bool exp_ready;

/* the one GPIO interrupt callback: pulse inputs and the power key */
static void on_gpio(uint gpio, uint32_t events)
{
    if (gpio < 4 && (events & GPIO_IRQ_EDGE_FALL))
        pulse_count[gpio]++;
    else if (gpio == UI_PIN_PWR_KEY && (events & GPIO_IRQ_EDGE_FALL))
        power_pressed = true;
    __sev();
}

void power_key_init(void)
{
    gpio_init(UI_PIN_PWR_KEY);
    gpio_set_dir(UI_PIN_PWR_KEY, GPIO_IN);
    gpio_pull_up(UI_PIN_PWR_KEY);
    gpio_set_irq_enabled_with_callback(UI_PIN_PWR_KEY, GPIO_IRQ_EDGE_FALL, true, on_gpio);
}

static void exp_init(void)
{
    if (exp_ready)
        return;
    exp_ready = true;
    i2c_init(i2c0, 100000);
    gpio_set_function(UI_PIN_EXP_8_9, GPIO_FUNC_I2C);
    gpio_set_function(UI_PIN_EXP_8_9 + 1, GPIO_FUNC_I2C);
    gpio_pull_up(UI_PIN_EXP_8_9);                    /* weak: boards usually bring their own pull-ups */
    gpio_pull_up(UI_PIN_EXP_8_9 + 1);
    for (uint p = 0; p < 4; p++) {
        gpio_init(p);
        gpio_set_dir(p, GPIO_IN);
        gpio_pull_up(p);
        gpio_set_irq_enabled_with_callback(p, GPIO_IRQ_EDGE_FALL, true, on_gpio);
    }
}

int sys_exp_i2c(uint8_t addr, const uint8_t *w, size_t wn, uint8_t *r, size_t rn)
{
    exp_init();
    absolute_time_t until = make_timeout_time_ms(20);
    if (wn && i2c_write_blocking_until(i2c0, addr, w, wn, rn > 0, until) != (int)wn)
        return -1;
    if (rn && i2c_read_blocking_until(i2c0, addr, r, rn, false, until) != (int)rn)
        return -1;
    if (!wn && !rn) {                                /* probe */
        uint8_t dummy;
        return i2c_read_blocking_until(i2c0, addr, &dummy, 1, false, until) == 1 ? 0 : -1;
    }
    return 0;
}

int sys_exp_input(int pin)
{
    exp_init();
    return pin >= 0 && pin < 4 ? gpio_get((uint)pin) : 1;
}

uint32_t sys_exp_count(int pin)
{
    exp_init();
    return pin >= 0 && pin < 4 ? pulse_count[pin] : 0;
}

/* ---------- log: USB console (when a PC is listening) ---------- */

void sys_log(const char *fmt, ...)
{
    char buf[200];
    int n = snprintf(buf, sizeof buf, "[%7lu] ", (unsigned long)sys_ms());
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(buf + n, sizeof buf - (size_t)n - 2, fmt, ap);
    va_end(ap);
    n += m < 0 ? 0 : MIN(m, (int)sizeof buf - n - 3);
    buf[n++] = '\r';
    buf[n++] = '\n';
    usb_log(buf, (size_t)n);
}

/* ---------- randomness: pico_rand mixes the RP2350 TRNG with other entropy ---------- */

void sys_random(void *buf, size_t n)
{
    uint8_t *b = buf;
    while (n) {
        uint32_t r = get_rand_32();
        for (int i = 0; i < 4 && n; i++, n--)
            *b++ = (uint8_t)(r >> (8 * i));
    }
}

/* ---------- the loop's housekeeping ---------- */

void platform_poll(void)
{
    link_poll();
    usb_task();
    poll_power_key();
    poll_card();
    int cx, cy;
    term_cursor_get(&cx, &cy);
    dvi_set_cursor(cx, cy);
}

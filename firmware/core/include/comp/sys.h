/* Platform interface: what the core needs from the device (firmware/ui) or the host simulator
 * (firmware/host). Every function here has exactly one implementation per platform. */
#ifndef COMP_SYS_H
#define COMP_SYS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* time */
uint32_t sys_ms(void);                  /* monotonic milliseconds */
time_t sys_time(void);                  /* wall clock, seconds since 1970 UTC (0 if never set) */
void sys_set_time(time_t t);
void sys_sleep_until_event(uint32_t max_ms); /* idle: WFI on the device, poll on the host */

/* random bytes for keys and nonces (the RP2350's TRNG on the device, getrandom() on the host) */
void sys_random(void *buf, size_t n);

/* input: next key from the keyboard (KEY_* code, 0 = none) */
int sys_key(void);

/* sound: square-wave beep on the piezo (freq 0 = silence) */
void sys_beep(int freq_hz, int ms);

/* display */
typedef enum { SCHEME_AMBER, SCHEME_GREEN, SCHEME_PAPER } scheme_t;
void sys_display_scheme(scheme_t s);
void sys_display_power(bool on);        /* panel 5 V (standby) */

/* power: from the NET MCU (BQ25798) */
typedef struct {
    int millivolts;
    int percent;                        /* 0..100, -1 unknown */
    bool charging, usb_present;
    int charge_ma;                      /* + into the pack, - out */
} battery_t;
battery_t sys_battery(void);
void sys_power_off(void);               /* ship mode via the charger: the pack is disconnected */
void sys_reboot(bool to_usb_boot);
void sys_net_update(void);              /* the NET MCU restarts as a USB drive on USB-C port 2 */
bool sys_net_outdated(void);            /* the NET MCU's firmware speaks an older link protocol */

/* storage roots: "/emmc" (internal 64 GB) and "/sd" (card, may be absent) */
bool sys_sd_present(void);

/* printer: raw bytes to the serial (UART1, RTS/CTS) or USB printer */
typedef enum { PRN_SERIAL, PRN_USB, PRN_FILE } prn_port_t;
int sys_print(prn_port_t port, const void *data, size_t len);   /* bytes accepted, -1 = no printer */

/* expansion header / serial terminal: UART1 shares pins with the printer port */
int sys_serial_open(int baud);
int sys_serial_read(void *buf, size_t len);
int sys_serial_write(const void *buf, size_t len);
void sys_serial_close(void);

/* expansion header J13 (3.3 V): GPIO0-3 as inputs, I2C0 on GPIO8/9 */
int sys_exp_i2c(uint8_t addr, const uint8_t *w, size_t wn, uint8_t *r, size_t rn);   /* 0 ok, -1 no answer */
int sys_exp_input(int pin);              /* level of input 0-3 (pulled up) */
uint32_t sys_exp_count(int pin);         /* falling edges on input 0-3 since start (pulse counting) */

/* USB drive mode: a PC connected to USB-C port 1 sees the eMMC and the microSD card as two drives.
 * The files are unmounted here meanwhile (two file systems must never write the same volume). */
typedef enum { USBDRIVE_OFF, USBDRIVE_IDLE, USBDRIVE_BUSY, USBDRIVE_EJECTED } usbdrive_t;
bool sys_usb_drive_start(void);          /* false: no PC on the USB-C port */
void sys_usb_drive_stop(void);           /* remounts the volumes */
usbdrive_t sys_usb_drive_state(void);

/* system log (USB serial on the device, stderr on the host) */
void sys_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif

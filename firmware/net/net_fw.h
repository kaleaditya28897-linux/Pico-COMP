/* Shared between the NET MCU's modules. */
#ifndef COMP_NET_FW_H
#define COMP_NET_FW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "link.h"

#define NET_FW_VERSION 20261203u      /* date-coded; HELLO carries it */

/* link_net.c */
void link_init(void);
void link_send(uint8_t type, const void *payload, size_t len);
void link_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void link_poll(void);                 /* dispatches received frames to the modules below */

/* keyscan.c */
void keyscan_init(void);
void keyscan_rescan(void);            /* resend every held key */
void keyscan_poll(void);              /* sends queued key events */

/* power.c: BQ25798 charger + TUSB320 USB-C controller */
void power_init(void);
void power_poll(void);                /* battery report, USB role, charge limits */
void power_off(void);                 /* ship mode */
void power_set_limits(uint16_t charge_ma, uint16_t input_ma);
void power_clock_changed(void);       /* clk_sys/clk_peri changed: redo the I2C timing */

/* wifi.c: CYW43 + lwIP, sockets for the UI MCU */
void wifi_init(void);
void wifi_poll(void);
bool wifi_on_frame(uint8_t type, const uint8_t *p, size_t len);
bool wifi_busy(void);                 /* the radio is on: keep polling quickly */

#endif

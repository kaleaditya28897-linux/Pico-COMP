/* Shared between the UI MCU's platform files. */
#ifndef COMP_PLATFORM_UI_H
#define COMP_PLATFORM_UI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "link.h"

/* link_ui.c */
void link_init(void);
void link_poll(void);                         /* decodes received frames and dispatches them */
void link_send(uint8_t type, const void *payload, size_t len);
void link_send_frame(const uint8_t *frame, size_t n);
uint32_t link_net_version(void);              /* 0 until the NET MCU said HELLO */
bool link_net_outdated(void);                 /* its HELLO carried another link protocol */

/* sys_ui.c */
void platform_poll(void);                     /* link, USB, card detect: called from sys_key() */
void ui_push_key(int key);
void ui_set_battery(const link_battery_t *b);
void ui_set_time_from_net(uint32_t unix_time);
void storage_init(void);
void power_key_init(void);

#endif

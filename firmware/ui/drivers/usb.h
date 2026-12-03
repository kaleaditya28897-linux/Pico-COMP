#ifndef COMP_UI_USB_H
#define COMP_UI_USB_H

#include <stdbool.h>
#include <stddef.h>

#include "link.h"

void usb_set_role(link_usb_role_t role);
link_usb_role_t usb_role(void);
void usb_task(void);
void usb_log(const char *s, size_t n);
int usb_print(const void *data, size_t len);  /* bytes queued, -1 = no USB printer */
bool usb_drive(bool on);                      /* false: not connected to a PC */
bool usb_drive_busy(void);                    /* the PC read or wrote in the last 1.5 s */
bool usb_drive_ejected(void);                 /* the PC ejected every unit */

#endif

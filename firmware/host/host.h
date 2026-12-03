/* Host simulator internals shared by the interactive simulator and the tests. */
#ifndef COMP_HOST_H
#define COMP_HOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stddef.h>

#include "comp/sys.h"

void host_init(const char *root);            /* data folder (holds emmc/ and sd/) */
const char *host_root(void);
void host_push_key(int key);
void host_push_text(const char *s);          /* every character as a key */
int host_keys_pending(void);
void host_set_battery(int percent, bool usb);
void host_advance_ms(unsigned ms);           /* tests: move the simulated clock */
void host_set_fake_clock(bool on);           /* tests: time only moves via host_advance_ms */
bool host_display_on(void);
scheme_t host_scheme(void);
const char *host_printed(size_t *len);       /* everything sent to sys_print */
void host_clear_printed(void);
int host_beeps(void);
void host_serial_device(const char *path);  /* comp_sim --serial: use a real port */
void host_serial_inject(const void *data, size_t n);   /* tests: bytes arriving at the device */
size_t host_serial_take(void *buf, size_t n);          /* tests: bytes the device sent */
void host_set_input(int pin, int level, uint32_t count);   /* expansion inputs 0-3 */
void host_sensors(bool present);                       /* fake BME280 (0x76) and SHT31 (0x44) */
void host_usb_pc(bool connected);                     /* a PC on USB-C port 1 */
void host_usb_eject(void);                             /* the PC ejects the drives */
size_t host_tls_peak(int sock);                         /* TLS heap peak of a socket (sizing TLS_HEAP) */

#endif

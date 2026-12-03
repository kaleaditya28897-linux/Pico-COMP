/* Network: Wi-Fi control and non-blocking TCP sockets.
 *
 * On the device the NET MCU owns the radio (CYW43439 + lwIP) and offers sockets to the UI MCU over the
 * UART link (firmware/common/link.h, MSG_SOCK_*); the protocols themselves (HTTP, IMAP/SMTP, IRC,
 * Gemini, Gopher, the sync web page) run on the UI MCU against this API. The host simulator implements
 * it with POSIX sockets, so every network app can be tested on a PC. Nothing here blocks: apps poll from
 * their tick handler.
 */
#ifndef COMP_NET_H
#define COMP_NET_H

#include <stdbool.h>
#include <stddef.h>

#define NET_MAX_SOCKETS 8

typedef enum { WIFI_OFF, WIFI_SCANNING, WIFI_CONNECTING, WIFI_CONNECTED, WIFI_FAILED } wifi_state_t;

typedef struct {
    char ssid[33];
    int rssi;
    bool secure;
} wifi_ap_t;

void wifi_enable(bool on);              /* radio power: off unless something needs it (battery) */
wifi_state_t wifi_state(void);
int wifi_scan(wifi_ap_t *out, int max);  /* starts / continues a scan: results so far (-1 = busy) */
void wifi_connect(const char *ssid, const char *pass);
const char *wifi_ip(void);              /* dotted quad or "" */

typedef enum { SOCK_FREE, SOCK_CONNECTING, SOCK_OPEN, SOCK_LISTENING, SOCK_CLOSED, SOCK_ERROR } sock_state_t;

int net_connect(const char *host, int port);   /* starts DNS + connect: socket id or -1 */
int net_listen(int port);                      /* listening socket id or -1 */
int net_accept(int listener);                  /* new socket id or -1 if none pending */
sock_state_t net_state(int s);
int net_send(int s, const void *buf, size_t n);  /* bytes queued (may be < n), -1 on error */
int net_recv(int s, void *buf, size_t n);        /* bytes read, 0 = nothing yet, -1 = closed or error */
void net_close(int s);
void net_poll(void);                    /* drive the platform (called by the main loop) */

#endif

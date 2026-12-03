/* UI <-> NET MCU link: UART0 (GPIO28/29) at LINK_BAUD, 8N1, frames
 *     [0xA5][type][len][payload: len bytes][crc8 over type, len, payload]
 * The receiver resynchronises on the next 0xA5 after a bad CRC. Multi-byte fields are little-endian.
 *
 * The NET MCU owns the keyboard, the charger and the radio; the UI MCU runs everything else. Keys are
 * sent as raw matrix positions (the UI decodes them with core/src/keymap.c, so a layout change only
 * touches the UI firmware). Sockets: the UI chooses every socket id (0..LINK_SOCKETS-1) and lwIP on the
 * NET side carries the bytes, with TLS done there too when asked (core/src/tls.c). Each direction has a credit window per socket: a side may have at most
 * LINK_WINDOW bytes of SOCK_DATA unacknowledged; the receiver returns credit with SOCK_ACK as its
 * application consumes the data, so neither MCU ever drops bytes.
 *
 * Both firmwares include this header; the codec below is plain C99 so the host tests can use it. */
#ifndef COMP_LINK_H
#define COMP_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define LINK_SYNC 0xA5
#define LINK_BAUD 2000000
#define LINK_MAX_PAYLOAD 255
#define LINK_SOCKETS 8
#define LINK_WINDOW 2048
#define LINK_DATA_CHUNK 240          /* socket bytes per SOCK_DATA frame (plus the id) */
#define LINK_PROTOCOL 4              /* bump on any change below; HELLO carries it */

typedef enum {
    /* NET -> UI */
    MSG_HELLO = 0x01,          /* u8 protocol, u32 firmware version (date-coded), u8 reset reason */
    MSG_KEY = 0x02,            /* u8 row, u8 col, u8 down */
    MSG_BATTERY = 0x03,        /* link_battery_t */
    MSG_POWER_KEY = 0x04,      /* (UI also sees GPIO37; this is the charger's view, for wake-up) */
    MSG_WIFI_STATE = 0x05,     /* u8 wifi_state_t, u8 ip[4], i8 rssi */
    MSG_SCAN_RESULT = 0x06,    /* i8 rssi, u8 secure, ssid (rest of payload, no NUL) */
    MSG_SCAN_DONE = 0x07,
    MSG_SOCK_STATE = 0x08,     /* u8 id, u8 sock_state_t */
    MSG_ACCEPT_READY = 0x09,   /* u8 listener id: a connection is waiting for MSG_SOCK_ACCEPT */
    MSG_TIME = 0x0A,           /* u32 unix time (from SNTP) */
    MSG_USB_ROLE = 0x0B,       /* u8 link_usb_role_t (TUSB320 attach state) */
    MSG_LOG = 0x0C,            /* text, for the UI's log */
    MSG_SOCK_TLS = 0x0D,       /* u8 id, u8 verify (tls.h TLSV_*), u8 sha256[32] of the server certificate;
                                  sent before SOCK_STATE OPEN (or ERROR, if the certificate failed) */
    MSG_SOCK_ERROR = 0x0E,     /* u8 id, text: why the socket failed; sent before SOCK_STATE ERROR */

    /* UI -> NET */
    MSG_PING = 0x40,           /* NET answers with HELLO */
    MSG_POWER_OFF = 0x41,      /* ship mode: the pack is disconnected until the power key or USB */
    MSG_WIFI_ENABLE = 0x42,    /* u8 on */
    MSG_WIFI_SCAN = 0x43,
    MSG_WIFI_CONNECT = 0x44,   /* u8 ssid_len, ssid, password (rest) */
    MSG_SOCK_CONNECT = 0x45,   /* u8 id, u16 port, u8 tls mode (tls.h), u32 UI clock (unix, 0 unknown),
                                  host name (rest). With TLS the NET MCU does the handshake and the
                                  socket carries plain text both ways */
    MSG_SOCK_LISTEN = 0x46,    /* u8 id, u16 port */
    MSG_SOCK_ACCEPT = 0x47,    /* u8 listener, u8 new id */
    MSG_SOCK_CLOSE = 0x48,     /* u8 id */
    MSG_TIME_SYNC = 0x49,      /* start SNTP now (if Wi-Fi is up) */
    MSG_CHARGE_LIMIT = 0x4A,   /* u16 charge current mA, u16 input current limit mA */
    MSG_KEY_RESCAN = 0x4B,     /* resend the keys that are held (after the UI restarts) */
    MSG_SOCK_STARTTLS = 0x4C,  /* u8 id, u8 tls mode, u32 UI clock, host name: an open plain socket
                                  becomes TLS; SOCK_STATE OPEN again after the handshake */
    MSG_NET_UPDATE = 0x4D,     /* the NET MCU restarts into its USB bootloader (USB-C port 2) */

    /* both ways */
    MSG_SOCK_DATA = 0x80,      /* u8 id, bytes */
    MSG_SOCK_ACK = 0x81,       /* u8 id, u16 bytes consumed (returns credit) */
} link_msg_t;

typedef enum { USB_NONE, USB_ROLE_DEVICE, USB_ROLE_HOST } link_usb_role_t;

typedef struct __attribute__((packed)) {
    uint16_t millivolts;
    int16_t charge_ma;         /* + into the pack */
    uint8_t percent;           /* 0..100, 255 unknown */
    uint8_t flags;             /* LINK_BAT_* */
    int8_t temp_c;             /* pack thermistor */
} link_battery_t;

#define LINK_BAT_CHARGING 0x01
#define LINK_BAT_USB 0x02
#define LINK_BAT_FULL 0x04
#define LINK_BAT_FAULT 0x08

/* ---- codec ---- */

static inline uint8_t link_crc8(uint8_t crc, const uint8_t *p, size_t n)
{
    /* CRC-8/ATM (poly 0x07) */
    while (n--) {
        crc ^= *p++;
        for (int b = 0; b < 8; b++)
            crc = crc & 0x80 ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
    }
    return crc;
}

/* writes a frame into out (at least len + 4 bytes); returns its size */
static inline size_t link_encode(uint8_t *out, uint8_t type, const void *payload, size_t len)
{
    if (len > LINK_MAX_PAYLOAD)
        len = LINK_MAX_PAYLOAD;
    out[0] = LINK_SYNC;
    out[1] = type;
    out[2] = (uint8_t)len;
    if (len)
        memcpy(out + 3, payload, len);
    out[3 + len] = link_crc8(0, out + 1, len + 2);
    return len + 4;
}

typedef struct {
    uint8_t state, type, len, pos;
    uint8_t buf[LINK_MAX_PAYLOAD];
    uint32_t bad;              /* frames dropped (CRC), for diagnostics */
} link_rx_t;

/* feeds one byte; returns true when a whole frame is in rx->type / rx->buf / rx->len */
static inline bool link_rx_byte(link_rx_t *rx, uint8_t c)
{
    switch (rx->state) {
    case 0:
        if (c == LINK_SYNC)
            rx->state = 1;
        return false;
    case 1:
        rx->type = c;
        rx->state = 2;
        return false;
    case 2:
        rx->len = c;
        rx->pos = 0;
        rx->state = c ? 3 : 4;
        return false;
    case 3:
        rx->buf[rx->pos++] = c;
        if (rx->pos == rx->len)
            rx->state = 4;
        return false;
    default: {
        rx->state = 0;
        uint8_t hdr[2] = {rx->type, rx->len};
        uint8_t crc = link_crc8(link_crc8(0, hdr, 2), rx->buf, rx->len);
        if (crc == c)
            return true;
        rx->bad++;
        return false;
    }
    }
}

static inline uint16_t link_u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t link_u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline void link_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void link_put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

#endif

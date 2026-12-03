/* net.h on the UI MCU: Wi-Fi and TCP sockets carried over the link to the NET MCU (see link.h for the
 * protocol and its credit windows). Portable: the link itself is a send function and a frame handler,
 * so the host tests run this file against a scripted NET MCU. */
#include <stdio.h>
#include <string.h>

#include "comp/net.h"
#include "comp/sys.h"
#include "comp/util.h"
#include "link.h"
#include "net_link.h"

typedef struct {
    sock_state_t st;
    uint8_t rx[LINK_WINDOW];
    uint16_t head, count;          /* ring of received bytes */
    uint16_t unacked;              /* consumed but not yet acknowledged */
    uint16_t credit;               /* bytes we may still send */
    uint8_t pending_accepts;       /* listeners: connections waiting */
    bool closing;                  /* closed here, waiting for the NET MCU's SOCK_STATE FREE */
    bool tls_info;
    uint8_t verify, fp[32];
    char err[80];
} lsock_t;

static lsock_t socks[LINK_SOCKETS];
static void (*send_frame)(const uint8_t *frame, size_t n);
static wifi_state_t wstate = WIFI_OFF;
static char ip[16];
static wifi_ap_t scan[16];
static int nscan;
static bool scanning;
static uint32_t scan_done_ms;
static bool have_scan;
static bool enabled;

static void send(uint8_t type, const void *p, size_t n)
{
    uint8_t f[LINK_MAX_PAYLOAD + 4];
    if (send_frame)
        send_frame(f, link_encode(f, type, p, n));
}

void netlink_init(void (*send_fn)(const uint8_t *frame, size_t n))
{
    send_frame = send_fn;
    memset(socks, 0, sizeof socks);
    wstate = WIFI_OFF;
    ip[0] = 0;
    nscan = 0;
    scanning = false;
    have_scan = false;
    enabled = false;
}

/* ---------- Wi-Fi ---------- */

void wifi_enable(bool on)
{
    if (on == enabled && (on || wstate == WIFI_OFF))
        return;
    enabled = on;
    uint8_t b = on;
    send(MSG_WIFI_ENABLE, &b, 1);
    if (!on) {
        wstate = WIFI_OFF;
        ip[0] = 0;
        return;
    }
    const char *ssid = cfg_get("wifi_ssid", "");
    if (*ssid)
        wifi_connect(ssid, cfg_get("wifi_pass", ""));
}

wifi_state_t wifi_state(void) { return wstate; }
const char *wifi_ip(void) { return wstate == WIFI_CONNECTED ? ip : ""; }

int wifi_scan(wifi_ap_t *out, int max)
{
    if (scanning)
        return -1;
    if (!have_scan || sys_ms() - scan_done_ms > 20000) {        /* results older than 20 s: scan again */
        if (!enabled)
            wifi_enable(true);
        nscan = 0;
        scanning = true;
        send(MSG_WIFI_SCAN, NULL, 0);
        return -1;
    }
    int n = MIN(max, nscan);
    memcpy(out, scan, sizeof scan[0] * (size_t)n);
    return n;
}

void wifi_connect(const char *ssid, const char *pass)
{
    uint8_t b[LINK_MAX_PAYLOAD];
    size_t sl = MIN(strlen(ssid), 32), pl = MIN(strlen(pass), 63);
    b[0] = (uint8_t)sl;
    memcpy(b + 1, ssid, sl);
    memcpy(b + 1 + sl, pass, pl);
    enabled = true;
    wstate = WIFI_CONNECTING;
    send(MSG_WIFI_CONNECT, b, 1 + sl + pl);
}

/* ---------- sockets ---------- */

static int free_slot(void)
{
    for (int i = 0; i < LINK_SOCKETS; i++)
        if (socks[i].st == SOCK_FREE && !socks[i].closing)
            return i;
    return -1;
}

static void reset_slot(int s, sock_state_t st)
{
    lsock_t *k = &socks[s];
    k->st = st;
    k->head = k->count = k->unacked = 0;
    k->credit = LINK_WINDOW;
    k->pending_accepts = 0;
    k->closing = false;
    k->tls_info = false;
    k->err[0] = 0;
}

static bool valid(int s) { return s >= 0 && s < LINK_SOCKETS && socks[s].st != SOCK_FREE && !socks[s].closing; }

int net_connect_tls(const char *host, int port, int tls_mode)
{
    int s = free_slot();
    if (s < 0 || wstate != WIFI_CONNECTED)
        return -1;
    reset_slot(s, SOCK_CONNECTING);
    uint8_t b[LINK_MAX_PAYLOAD];
    size_t hl = MIN(strlen(host), LINK_MAX_PAYLOAD - 8);
    b[0] = (uint8_t)s;
    link_put16(b + 1, (uint16_t)port);
    b[3] = (uint8_t)tls_mode;
    link_put32(b + 4, (uint32_t)sys_time());
    memcpy(b + 8, host, hl);
    send(MSG_SOCK_CONNECT, b, 8 + hl);
    return s;
}

int net_connect(const char *host, int port) { return net_connect_tls(host, port, 0); }

bool net_tls_info(int s, uint8_t *verify, uint8_t fp[32])
{
    if (s < 0 || s >= LINK_SOCKETS || !socks[s].tls_info)
        return false;
    if (verify)
        *verify = socks[s].verify;
    if (fp)
        memcpy(fp, socks[s].fp, 32);
    return true;
}

const char *net_error(int s) { return s >= 0 && s < LINK_SOCKETS ? socks[s].err : ""; }

bool net_starttls(int s, const char *host, int tls_mode)
{
    if (!valid(s) || socks[s].st != SOCK_OPEN)
        return false;
    socks[s].st = SOCK_CONNECTING;
    socks[s].tls_info = false;
    uint8_t b[LINK_MAX_PAYLOAD];
    size_t hl = MIN(strlen(host), LINK_MAX_PAYLOAD - 6);
    b[0] = (uint8_t)s;
    b[1] = (uint8_t)tls_mode;
    link_put32(b + 2, (uint32_t)sys_time());
    memcpy(b + 6, host, hl);
    send(MSG_SOCK_STARTTLS, b, 6 + hl);
    return true;
}

int net_listen(int port)
{
    int s = free_slot();
    if (s < 0 || wstate != WIFI_CONNECTED)
        return -1;
    reset_slot(s, SOCK_LISTENING);
    uint8_t b[3] = {(uint8_t)s};
    link_put16(b + 1, (uint16_t)port);
    send(MSG_SOCK_LISTEN, b, 3);
    return s;
}

int net_accept(int listener)
{
    if (!valid(listener) || socks[listener].st != SOCK_LISTENING || !socks[listener].pending_accepts)
        return -1;
    int s = free_slot();
    if (s < 0)
        return -1;                             /* stays pending until a slot frees */
    socks[listener].pending_accepts--;
    reset_slot(s, SOCK_OPEN);
    uint8_t b[2] = {(uint8_t)listener, (uint8_t)s};
    send(MSG_SOCK_ACCEPT, b, 2);
    return s;
}

sock_state_t net_state(int s)
{
    if (s < 0 || s >= LINK_SOCKETS)
        return SOCK_FREE;
    return socks[s].st;
}

int net_send(int s, const void *buf, size_t n)
{
    if (!valid(s) || socks[s].st != SOCK_OPEN)
        return -1;
    lsock_t *k = &socks[s];
    size_t total = MIN(n, k->credit);
    const uint8_t *p = buf;
    uint8_t b[LINK_DATA_CHUNK + 1];
    b[0] = (uint8_t)s;
    for (size_t done = 0; done < total;) {
        size_t c = MIN(total - done, LINK_DATA_CHUNK);
        memcpy(b + 1, p + done, c);
        send(MSG_SOCK_DATA, b, c + 1);
        done += c;
    }
    k->credit = (uint16_t)(k->credit - total);
    return (int)total;
}

static void ack(int s, bool force)
{
    lsock_t *k = &socks[s];
    if (!k->unacked || (!force && k->unacked < LINK_WINDOW / 4))
        return;
    uint8_t b[3] = {(uint8_t)s};
    link_put16(b + 1, k->unacked);
    send(MSG_SOCK_ACK, b, 3);
    k->unacked = 0;
}

int net_recv(int s, void *buf, size_t n)
{
    if (!valid(s))
        return -1;
    lsock_t *k = &socks[s];
    if (!k->count)
        return k->st == SOCK_CLOSED || k->st == SOCK_ERROR ? -1 : 0;
    size_t got = 0;
    uint8_t *out = buf;
    while (got < n && k->count) {
        size_t run = MIN((size_t)k->count, (size_t)(LINK_WINDOW - k->head));
        run = MIN(run, n - got);
        memcpy(out + got, k->rx + k->head, run);
        k->head = (uint16_t)((k->head + run) % LINK_WINDOW);
        k->count = (uint16_t)(k->count - run);
        got += run;
    }
    k->unacked = (uint16_t)(k->unacked + got);
    ack(s, k->count == 0);
    return (int)got;
}

void net_close(int s)
{
    if (!valid(s))
        return;
    /* frames for this id may still be in flight: the slot is reused only after the NET MCU says FREE */
    uint8_t b = (uint8_t)s;
    send(MSG_SOCK_CLOSE, &b, 1);
    socks[s].st = SOCK_FREE;
    socks[s].closing = true;
}

void net_poll(void) {}

/* ---------- frames from the NET MCU ---------- */

bool netlink_on_frame(uint8_t type, const uint8_t *p, size_t len)
{
    switch (type) {
    case MSG_WIFI_STATE:
        if (len >= 5) {
            wstate = (wifi_state_t)p[0];
            snprintf(ip, sizeof ip, "%u.%u.%u.%u", p[1], p[2], p[3], p[4]);
            if (wstate != WIFI_CONNECTED)
                for (int i = 0; i < LINK_SOCKETS; i++)
                    if (socks[i].st == SOCK_OPEN || socks[i].st == SOCK_CONNECTING || socks[i].st == SOCK_LISTENING)
                        socks[i].st = SOCK_ERROR;
        }
        return true;
    case MSG_SCAN_RESULT:
        if (len >= 2 && nscan < (int)COUNT(scan)) {
            size_t sl = MIN(len - 2, 32);
            /* the same network seen on several channels: keep the strongest */
            char ssid[33];
            memcpy(ssid, p + 2, sl);
            ssid[sl] = 0;
            if (!ssid[0])
                return true;                   /* hidden network */
            for (int i = 0; i < nscan; i++)
                if (!strcmp(scan[i].ssid, ssid)) {
                    scan[i].rssi = MAX(scan[i].rssi, (int8_t)p[0]);
                    return true;
                }
            str_copy(scan[nscan].ssid, ssid, sizeof scan[0].ssid);
            scan[nscan].rssi = (int8_t)p[0];
            scan[nscan].secure = p[1] != 0;
            nscan++;
        }
        return true;
    case MSG_SCAN_DONE: {
        scanning = false;
        scan_done_ms = sys_ms();
        have_scan = true;
        for (int i = 1; i < nscan; i++)        /* strongest first */
            for (int j = i; j > 0 && scan[j].rssi > scan[j - 1].rssi; j--) {
                wifi_ap_t t = scan[j];
                scan[j] = scan[j - 1];
                scan[j - 1] = t;
            }
        return true;
    }
    case MSG_SOCK_STATE:
        if (len >= 2 && p[0] < LINK_SOCKETS && socks[p[0]].closing) {
            if (p[1] == SOCK_FREE)
                socks[p[0]].closing = false;
        } else if (len >= 2 && p[0] < LINK_SOCKETS && socks[p[0]].st != SOCK_FREE) {
            sock_state_t st = (sock_state_t)p[1];
            if (st == SOCK_OPEN && socks[p[0]].st == SOCK_LISTENING)
                return true;
            socks[p[0]].st = st;
        }
        return true;
    case MSG_SOCK_TLS:
        if (len >= 34 && valid(p[0])) {
            socks[p[0]].tls_info = true;
            socks[p[0]].verify = p[1];
            memcpy(socks[p[0]].fp, p + 2, 32);
        }
        return true;
    case MSG_SOCK_ERROR:
        if (len >= 1 && valid(p[0])) {
            size_t n = MIN(len - 1, sizeof socks[0].err - 1);
            memcpy(socks[p[0]].err, p + 1, n);
            socks[p[0]].err[n] = 0;
        }
        return true;
    case MSG_ACCEPT_READY:
        if (len >= 1 && p[0] < LINK_SOCKETS && socks[p[0]].st == SOCK_LISTENING)
            socks[p[0]].pending_accepts++;
        return true;
    case MSG_SOCK_DATA:
        if (len >= 1 && valid(p[0])) {
            lsock_t *k = &socks[p[0]];
            size_t n = len - 1;
            if (n > (size_t)(LINK_WINDOW - k->count)) {
                sys_log("net: socket %d overran its window", p[0]);
                n = (size_t)(LINK_WINDOW - k->count);
            }
            for (size_t i = 0; i < n; i++)
                k->rx[(k->head + k->count + i) % LINK_WINDOW] = p[1 + i];
            k->count = (uint16_t)(k->count + n);
        }
        return true;
    case MSG_SOCK_ACK:
        if (len >= 3 && valid(p[0])) {
            uint32_t c = socks[p[0]].credit + link_u16(p + 1);
            socks[p[0]].credit = (uint16_t)MIN(c, LINK_WINDOW);
        }
        return true;
    default:
        return false;
    }
}

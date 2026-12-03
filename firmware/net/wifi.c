/* Wi-Fi on the NET MCU: the RM2 module (CYW43439, gSPI over PIO; clock on GPIO26) with lwIP, polled.
 * The radio is powered only between MSG_WIFI_ENABLE on and off. Sockets are lwIP raw TCP pcbs that
 * carry bytes for the UI MCU under the link's credit windows (link.h): received data is forwarded as
 * the UI's window allows and acknowledged to the peer (tcp_recved) only when the UI has consumed it,
 * so TCP flow control reaches all the way to the app. SNTP sets the UI's clock after each connect.
 *
 * TLS (core/src/tls.c) runs here for sockets the UI opens with a TLS mode: the UI exchanges plain
 * text, so its RAM stays free for the apps. Each session gets one of NTLS memory blocks. The core runs
 * at 150 MHz while the radio is on (handshakes take a fraction of a second) and 48 MHz otherwise. */
#include <string.h>

#include "lwip/dns.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "comp/tls.h"
#include "net_fw.h"
#include "pico/cyw43_arch.h"
#include "pico/rand.h"
#include "pico/stdlib.h"
#include "hardware/clocks.h"

/* sock_state_t and wifi_state_t values as in core/include/comp/net.h */
enum { S_FREE, S_CONNECTING, S_OPEN, S_LISTENING, S_CLOSED, S_ERROR };
enum { W_OFF, W_SCANNING, W_CONNECTING, W_CONNECTED, W_FAILED };

typedef struct {
    bool used;
    uint8_t state;
    struct tcp_pcb *pcb;
    struct pbuf *rxq;          /* from the peer, not yet sent to the UI */
    uint16_t credit;           /* bytes the UI can still take */
    uint16_t unacked_rx;       /* sent to the UI, not yet tcp_recved */
    uint8_t tx[LINK_WINDOW];   /* from the UI, not yet accepted by tcp_write */
    uint16_t tx_len;
    bool peer_closed;
    uint16_t port;
    int8_t listener;           /* pending accepts: the listener's id */
    uint8_t tls_mode;
    int8_t tls_slot;           /* -1: plain */
    tls_t *tls;
    bool handshaking;
    char host[64];
} nsock_t;

#define NTLS 4
static uint8_t tls_blocks[NTLS][TLS_HEAP] __attribute__((aligned(8)));
static bool tls_used[NTLS];
static uint32_t net_time, net_time_ms;     /* from SNTP or the UI's clock */

static nsock_t socks[LINK_SOCKETS];
#define NPEND 4
static nsock_t pend[NPEND];    /* accepted connections the UI has not taken yet */

static bool radio_on;
static uint8_t wstate = W_OFF;
static bool scanning;
static uint32_t sntp_next;
static struct udp_pcb *sntp_pcb;

/* ---------- reporting ---------- */

static void send_state(int id, uint8_t st)
{
    uint8_t b[2] = {(uint8_t)id, st};
    link_send(MSG_SOCK_STATE, b, 2);
}

static void send_error(int id, const char *why)
{
    uint8_t b[1 + 80] = {(uint8_t)id};
    size_t n = strlen(why);
    if (n > 80)
        n = 80;
    memcpy(b + 1, why, n);
    link_send(MSG_SOCK_ERROR, b, 1 + n);
}

static void fail(int id, const char *why)
{
    nsock_t *s = &socks[id];
    if (why)
        send_error(id, why);
    s->state = S_ERROR;
    send_state(id, S_ERROR);
}

static void report_wifi(void)
{
    uint8_t b[6] = {wstate};
    if (wstate == W_CONNECTED) {
        const ip4_addr_t *ip = netif_ip4_addr(netif_default);
        memcpy(b + 1, &ip->addr, 4);
        int32_t rssi = 0;
        cyw43_wifi_get_rssi(&cyw43_state, &rssi);
        b[5] = (uint8_t)(int8_t)rssi;
    }
    link_send(MSG_WIFI_STATE, b, 6);
}

/* ---------- moving bytes ---------- */

static void tls_step(int id);

static void forward_rx(int id)
{
    nsock_t *s = &socks[id];
    uint8_t b[LINK_DATA_CHUNK + 1];
    b[0] = (uint8_t)id;
    if (s->tls) {
        if (s->handshaking) {
            tls_step(id);
            return;
        }
        while (s->credit && s->state == S_OPEN) {
            uint16_t want = s->credit < LINK_DATA_CHUNK ? s->credit : LINK_DATA_CHUNK;
            int r = tls_read(s->tls, b + 1, want);
            if (r == TLS_AGAIN)
                break;
            if (r == TLS_EOF) {
                s->state = S_CLOSED;
                send_state(id, S_CLOSED);
                return;
            }
            if (r < 0) {
                fail(id, tls_error(s->tls));
                return;
            }
            link_send(MSG_SOCK_DATA, b, (size_t)r + 1);
            s->credit = (uint16_t)(s->credit - r);
        }
        if (s->state == S_OPEN && s->peer_closed && !s->rxq && !tls_pending(s->tls)) {
            s->state = S_CLOSED;
            send_state(id, S_CLOSED);
        }
        return;
    }
    while (s->rxq && s->credit) {
        uint16_t n = s->rxq->tot_len;
        if (n > s->credit)
            n = s->credit;
        if (n > LINK_DATA_CHUNK)
            n = LINK_DATA_CHUNK;
        pbuf_copy_partial(s->rxq, b + 1, n, 0);
        s->rxq = pbuf_free_header(s->rxq, n);
        link_send(MSG_SOCK_DATA, b, (size_t)n + 1);
        s->credit = (uint16_t)(s->credit - n);
        s->unacked_rx = (uint16_t)(s->unacked_rx + n);
    }
    if (!s->rxq && s->peer_closed && s->state == S_OPEN) {
        s->state = S_CLOSED;
        send_state(id, S_CLOSED);
    }
}

static void flush_tx(int id)
{
    nsock_t *s = &socks[id];
    if (!s->pcb || !s->tx_len || s->state != S_OPEN)
        return;
    if (s->tls) {
        int w = tls_write(s->tls, s->tx, s->tx_len);
        if (w == TLS_AGAIN)
            return;
        if (w < 0) {
            fail(id, tls_error(s->tls));
            return;
        }
        memmove(s->tx, s->tx + w, s->tx_len - w);
        s->tx_len = (uint16_t)(s->tx_len - w);
        uint8_t b[3] = {(uint8_t)id};
        link_put16(b + 1, (uint16_t)w);
        link_send(MSG_SOCK_ACK, b, 3);
        return;
    }
    uint16_t n = tcp_sndbuf(s->pcb);
    if (n > s->tx_len)
        n = s->tx_len;
    if (!n || tcp_write(s->pcb, s->tx, n, TCP_WRITE_FLAG_COPY) != ERR_OK)
        return;
    tcp_output(s->pcb);
    memmove(s->tx, s->tx + n, s->tx_len - n);
    s->tx_len = (uint16_t)(s->tx_len - n);
    /* the UI's credit comes back as lwIP takes the bytes (they are copied; the window is our buffer) */
    uint8_t b[3] = {(uint8_t)id};
    link_put16(b + 1, n);
    link_send(MSG_SOCK_ACK, b, 3);
}

/* ---------- TLS ---------- */

void tls_random(void *buf, size_t n)
{
    uint8_t *p = buf;
    while (n) {
        uint32_t r = get_rand_32();
        size_t k = n < 4 ? n : 4;
        memcpy(p, &r, k);
        p += k;
        n -= k;
    }
}

uint32_t tls_ms(void) { return to_ms_since_boot(get_absolute_time()); }

static uint32_t now_unix(void) { return net_time ? net_time + (tls_ms() - net_time_ms) / 1000 : 0; }

static int bio_send(void *ctx, const uint8_t *buf, size_t n)
{
    nsock_t *s = ctx;
    if (!s->pcb)
        return -1;
    uint16_t room = tcp_sndbuf(s->pcb);
    if (n > room)
        n = room;
    if (!n)
        return 0;
    if (tcp_write(s->pcb, buf, (u16_t)n, TCP_WRITE_FLAG_COPY) != ERR_OK)
        return 0;
    tcp_output(s->pcb);
    return (int)n;
}

static int bio_recv(void *ctx, uint8_t *buf, size_t n)
{
    nsock_t *s = ctx;
    if (!s->rxq)
        return s->peer_closed || !s->pcb ? -1 : 0;
    uint16_t k = s->rxq->tot_len < n ? s->rxq->tot_len : (uint16_t)n;
    pbuf_copy_partial(s->rxq, buf, k, 0);
    s->rxq = pbuf_free_header(s->rxq, k);
    if (s->pcb)
        tcp_recved(s->pcb, k);                 /* ciphertext is taken as the UI has room for plain text */
    return k;
}

static void tls_release(nsock_t *s)
{
    if (s->tls) {
        tls_free(s->tls);
        s->tls = NULL;
    }
    if (s->tls_slot >= 0)
        tls_used[s->tls_slot] = false;
    s->tls_slot = -1;
}

static void tls_step(int id)
{
    nsock_t *s = &socks[id];
    int r = tls_handshake(s->tls);
    if (r == TLS_AGAIN) {
        if ((s->peer_closed && !s->rxq) || !s->pcb) {
            s->handshaking = false;
            fail(id, "The server closed the connection");
        }
        return;
    }
    uint8_t b[34] = {(uint8_t)id, tls_verify(s->tls)};
    memcpy(b + 2, tls_fingerprint(s->tls), 32);
    link_send(MSG_SOCK_TLS, b, sizeof b);
    s->handshaking = false;
    if (r == TLS_FAIL) {
        fail(id, tls_error(s->tls));
        return;
    }
    s->state = S_OPEN;
    send_state(id, S_OPEN);
    flush_tx(id);
    forward_rx(id);
}

static int id_of(nsock_t *s)
{
    if (s >= socks && s < socks + LINK_SOCKETS)
        return (int)(s - socks);
    return -1;                                 /* a pending accept */
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    nsock_t *s = arg;
    if (!s)
        return ERR_ABRT;
    if (!p) {
        s->peer_closed = true;
    } else {
        if (s->rxq)
            pbuf_cat(s->rxq, p);
        else
            s->rxq = p;
    }
    int id = id_of(s);
    if (id >= 0)
        forward_rx(id);
    return ERR_OK;
}

static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    nsock_t *s = arg;
    int id = s ? id_of(s) : -1;
    if (id >= 0)
        flush_tx(id);
    return ERR_OK;
}

static void on_err(void *arg, err_t err)
{
    nsock_t *s = arg;
    if (!s)
        return;
    s->pcb = NULL;                              /* lwIP has freed it */
    int id = id_of(s);
    if (id >= 0) {
        forward_rx(id);
        if (s->state != S_CLOSED && s->state != S_ERROR) {
            s->state = err == ERR_RST || err == ERR_CLSD ? S_CLOSED : S_ERROR;
            send_state(id, s->state);
        }
    } else
        s->used = false;                       /* a pending accept died before the UI took it */
}

static void attach(nsock_t *s, struct tcp_pcb *pcb)
{
    s->pcb = pcb;
    tcp_arg(pcb, s);
    tcp_recv(pcb, on_recv);
    tcp_sent(pcb, on_sent);
    tcp_err(pcb, on_err);
}

static err_t on_connected(void *arg, struct tcp_pcb *pcb, err_t err)
{
    nsock_t *s = arg;
    int id = id_of(s);
    if (err != ERR_OK) {
        fail(id, "Could not connect");
        return ERR_OK;
    }
    if (s->tls) {                              /* open once the handshake is done */
        s->handshaking = true;
        tls_step(id);
        return ERR_OK;
    }
    s->state = S_OPEN;
    send_state(id, s->state);
    flush_tx(id);
    return ERR_OK;
}

static void dns_done(const char *name, const ip_addr_t *addr, void *arg)
{
    int id = (int)(intptr_t)arg;
    nsock_t *s = &socks[id];
    if (!s->used || s->state != S_CONNECTING || s->pcb)
        return;                                /* closed meanwhile */
    if (!addr) {
        fail(id, "The server's name was not found");
        return;
    }
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (!pcb) {
        fail(id, "Out of network memory");
        return;
    }
    attach(s, pcb);
    if (tcp_connect(pcb, addr, s->port, on_connected) != ERR_OK) {
        tcp_abort(pcb);
        s->pcb = NULL;
        fail(id, "Could not connect");
    }
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    int listener = (int)(intptr_t)arg;
    if (err != ERR_OK || !pcb)
        return ERR_VAL;
    for (int i = 0; i < NPEND; i++)
        if (!pend[i].used) {
            memset(&pend[i], 0, sizeof pend[i]);
            pend[i].tls_slot = -1;
            pend[i].used = true;
            pend[i].state = S_OPEN;
            pend[i].listener = (int8_t)listener;
            attach(&pend[i], pcb);
            uint8_t b = (uint8_t)listener;
            link_send(MSG_ACCEPT_READY, &b, 1);
            return ERR_OK;
        }
    tcp_abort(pcb);                            /* too many waiting */
    return ERR_ABRT;
}

static void release(int id)
{
    nsock_t *s = &socks[id];
    if (s->pcb) {
        tcp_arg(s->pcb, NULL);
        tcp_recv(s->pcb, NULL);
        tcp_sent(s->pcb, NULL);
        tcp_err(s->pcb, NULL);
        if (s->state == S_LISTENING)
            tcp_close(s->pcb);
        else if (tcp_close(s->pcb) != ERR_OK)
            tcp_abort(s->pcb);
    }
    tls_release(s);
    if (s->rxq)
        pbuf_free(s->rxq);
    /* pending accepts of a closed listener go too */
    for (int i = 0; i < NPEND; i++)
        if (pend[i].used && pend[i].listener == id && s->state == S_LISTENING) {
            if (pend[i].pcb) {
                tcp_arg(pend[i].pcb, NULL);
                tcp_abort(pend[i].pcb);
            }
            if (pend[i].rxq)
                pbuf_free(pend[i].rxq);
            pend[i].used = false;
        }
    memset(s, 0, sizeof *s);
    s->tls_slot = -1;
}

/* ---------- SNTP ---------- */

static void sntp_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
    uint8_t m[48];
    if (p->tot_len >= 48 && pbuf_copy_partial(p, m, 48, 0) == 48 && (m[0] & 7) == 4) {
        uint32_t secs = (uint32_t)m[40] << 24 | (uint32_t)m[41] << 16 | (uint32_t)m[42] << 8 | m[43];
        if (secs > 2208988800u) {
            uint8_t b[4];
            link_put32(b, secs - 2208988800u);      /* 1900 -> 1970 */
            net_time = secs - 2208988800u;
            net_time_ms = tls_ms();
            link_send(MSG_TIME, b, 4);
        }
    }
    pbuf_free(p);
}

static void sntp_dns(const char *name, const ip_addr_t *addr, void *arg)
{
    if (!addr || !sntp_pcb)
        return;
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, 48, PBUF_RAM);
    if (!p)
        return;
    memset(p->payload, 0, 48);
    ((uint8_t *)p->payload)[0] = 0x23;            /* version 4, client */
    udp_sendto(sntp_pcb, p, addr, 123);
    pbuf_free(p);
}

static void sntp_query(void)
{
    if (!sntp_pcb) {
        sntp_pcb = udp_new_ip_type(IPADDR_TYPE_V4);
        if (!sntp_pcb)
            return;
        udp_recv(sntp_pcb, sntp_recv, NULL);
    }
    ip_addr_t a;
    if (dns_gethostbyname("pool.ntp.org", &a, sntp_dns, NULL) == ERR_OK)
        sntp_dns(NULL, &a, NULL);
}

/* ---------- radio ---------- */

static int scan_cb(void *env, const cyw43_ev_scan_result_t *r)
{
    if (!r)
        return 0;
    uint8_t b[2 + 32];
    b[0] = (uint8_t)(int8_t)r->rssi;
    b[1] = r->auth_mode != 0;
    size_t n = r->ssid_len > 32 ? 32 : r->ssid_len;
    memcpy(b + 2, r->ssid, n);
    link_send(MSG_SCAN_RESULT, b, 2 + n);
    return 0;
}

/* 150 MHz while the radio is on, 48 MHz otherwise; the link UART follows the new clock */
static void clock_fast(bool on)
{
    uint32_t khz = on ? 150000 : 48000;
    if (clock_get_hz(clk_sys) == khz * 1000)
        return;
    uart_tx_wait_blocking(uart0);
    set_sys_clock_khz(khz, true);
    clock_configure(clk_peri, 0, CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS, khz * 1000, khz * 1000);
    uart_set_baudrate(uart0, LINK_BAUD);
    power_clock_changed();
}

static void radio(bool on)
{
    if (on == radio_on)
        return;
    if (on) {
        clock_fast(true);
        if (cyw43_arch_init()) {
            link_logf("wifi: CYW43 did not start");
            wstate = W_FAILED;
            report_wifi();
            return;
        }
        cyw43_arch_enable_sta_mode();
        radio_on = true;
        wstate = W_OFF;
    } else {
        for (int i = 0; i < LINK_SOCKETS; i++)
            if (socks[i].used) {
                release(i);
                socks[i].used = true;          /* the UI still owns the id until it closes it */
                socks[i].state = S_ERROR;
            }
        if (sntp_pcb) {
            udp_remove(sntp_pcb);
            sntp_pcb = NULL;
        }
        cyw43_arch_deinit();
        clock_fast(false);
        radio_on = false;
        scanning = false;
        wstate = W_OFF;
    }
    report_wifi();
}

void wifi_init(void)
{
    for (int i = 0; i < LINK_SOCKETS; i++)
        socks[i].tls_slot = -1;
    for (int i = 0; i < NPEND; i++)
        pend[i].tls_slot = -1;
}

bool wifi_busy(void) { return radio_on; }

void wifi_poll(void)
{
    if (!radio_on)
        return;
    cyw43_arch_poll();
    if (scanning && !cyw43_wifi_scan_active(&cyw43_state)) {
        scanning = false;
        link_send(MSG_SCAN_DONE, NULL, 0);
    }
    if (wstate == W_CONNECTING || wstate == W_CONNECTED) {
        int ls = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
        uint8_t st = wstate;
        if (ls == CYW43_LINK_UP)
            st = W_CONNECTED;
        else if (ls == CYW43_LINK_FAIL || ls == CYW43_LINK_NONET || ls == CYW43_LINK_BADAUTH)
            st = W_FAILED;
        else if (wstate == W_CONNECTED && ls != CYW43_LINK_UP)
            st = W_CONNECTING;                 /* dropped: the driver reconnects */
        if (st != wstate) {
            wstate = st;
            report_wifi();
            if (st == W_CONNECTED)
                sntp_next = 0;
        }
    }
    uint32_t now = to_ms_since_boot(get_absolute_time());
    if (wstate == W_CONNECTED && (int32_t)(now - sntp_next) >= 0) {
        sntp_query();
        sntp_next = now + 6 * 3600 * 1000u;    /* again in 6 h */
    }
    for (int i = 0; i < LINK_SOCKETS; i++)
        if (socks[i].used) {
            forward_rx(i);
            flush_tx(i);
        }
}

bool wifi_on_frame(uint8_t type, const uint8_t *p, size_t len)
{
    switch (type) {
    case MSG_WIFI_ENABLE:
        if (len >= 1)
            radio(p[0] != 0);
        return true;
    case MSG_WIFI_SCAN:
        radio(true);
        if (radio_on) {
            cyw43_wifi_scan_options_t opts = {0};
            scanning = cyw43_wifi_scan(&cyw43_state, &opts, NULL, scan_cb) == 0;
            if (!scanning)
                link_send(MSG_SCAN_DONE, NULL, 0);
        }
        return true;
    case MSG_WIFI_CONNECT: {
        if (len < 1 || p[0] > 32 || (size_t)p[0] + 1 > len)
            return true;
        radio(true);
        if (!radio_on)
            return true;
        char ssid[33], pass[64];
        size_t sl = p[0], pl = len - 1 - sl;
        if (pl > 63)
            pl = 63;
        memcpy(ssid, p + 1, sl);
        ssid[sl] = 0;
        memcpy(pass, p + 1 + sl, pl);
        pass[pl] = 0;
        cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
        int r = cyw43_arch_wifi_connect_async(ssid, pl ? pass : NULL, pl ? CYW43_AUTH_WPA2_MIXED_PSK : CYW43_AUTH_OPEN);
        wstate = r == 0 ? W_CONNECTING : W_FAILED;
        report_wifi();
        return true;
    }
    case MSG_TIME_SYNC: sntp_next = 0; return true;
    case MSG_SOCK_CONNECT: {
        if (len < 9 || p[0] >= LINK_SOCKETS)
            return true;
        int id = p[0];
        release(id);
        nsock_t *s = &socks[id];
        s->used = true;
        s->state = S_CONNECTING;
        s->credit = LINK_WINDOW;
        s->port = link_u16(p + 1);
        s->tls_mode = p[3];
        uint32_t ui_time = link_u32(p + 4);
        if (ui_time > 1700000000u && !net_time) {   /* the UI's clock, until SNTP answers */
            net_time = ui_time;
            net_time_ms = tls_ms();
        }
        char host[LINK_MAX_PAYLOAD];
        memcpy(host, p + 8, len - 8);
        host[len - 8] = 0;
        if (wstate != W_CONNECTED) {
            fail(id, "Wi-Fi is not connected");
            return true;
        }
        if (s->tls_mode) {
            for (int k = 0; k < NTLS; k++)
                if (!tls_used[k]) {
                    s->tls_slot = (int8_t)k;
                    break;
                }
            if (s->tls_slot < 0) {
                fail(id, "Too many secure connections open");
                return true;
            }
            tls_used[s->tls_slot] = true;
            s->tls = tls_new(tls_blocks[s->tls_slot], TLS_HEAP, host, s->tls_mode, now_unix(), bio_send, bio_recv, s);
            if (!s->tls) {
                tls_release(s);
                fail(id, "Out of memory for the secure connection");
                return true;
            }
        }
        ip_addr_t a;
        err_t e = dns_gethostbyname(host, &a, dns_done, (void *)(intptr_t)id);
        if (e == ERR_OK)
            dns_done(host, &a, (void *)(intptr_t)id);
        else if (e != ERR_INPROGRESS)
            fail(id, "The server's name was not found");
        return true;
    }
    case MSG_SOCK_STARTTLS: {
        if (len < 7 || p[0] >= LINK_SOCKETS || !socks[p[0]].used)
            return true;
        int id = p[0];
        nsock_t *s = &socks[id];
        if (s->state != S_OPEN || s->tls || !s->pcb || !p[1]) {
            fail(id, "Cannot start a secure connection here");
            return true;
        }
        uint32_t ui_time = link_u32(p + 2);
        if (ui_time > 1700000000u && !net_time) {
            net_time = ui_time;
            net_time_ms = tls_ms();
        }
        char host[LINK_MAX_PAYLOAD];
        memcpy(host, p + 6, len - 6);
        host[len - 6] = 0;
        for (int k = 0; k < NTLS; k++)
            if (!tls_used[k]) {
                s->tls_slot = (int8_t)k;
                break;
            }
        if (s->tls_slot < 0) {
            fail(id, "Too many secure connections open");
            return true;
        }
        tls_used[s->tls_slot] = true;
        s->tls_mode = p[1];
        if (s->unacked_rx) {                   /* plain bytes the UI has not acknowledged: TLS reads ahead */
            tcp_recved(s->pcb, s->unacked_rx);
            s->unacked_rx = 0;
        }
        s->tls = tls_new(tls_blocks[s->tls_slot], TLS_HEAP, host, s->tls_mode, now_unix(), bio_send, bio_recv, s);
        if (!s->tls) {
            tls_release(s);
            fail(id, "Out of memory for the secure connection");
            return true;
        }
        s->state = S_CONNECTING;
        s->handshaking = true;
        tls_step(id);
        return true;
    }
    case MSG_SOCK_LISTEN: {
        if (len < 3 || p[0] >= LINK_SOCKETS)
            return true;
        int id = p[0];
        release(id);
        nsock_t *s = &socks[id];
        s->used = true;
        s->state = S_ERROR;
        struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
        if (pcb) {
            ip_set_option(pcb, SOF_REUSEADDR);
            if (tcp_bind(pcb, IP_ANY_TYPE, link_u16(p + 1)) == ERR_OK) {
                struct tcp_pcb *l = tcp_listen_with_backlog(pcb, NPEND);
                if (l) {
                    s->pcb = l;
                    s->state = S_LISTENING;
                    tcp_arg(l, (void *)(intptr_t)id);
                    tcp_accept(l, on_accept);
                } else
                    tcp_close(pcb);
            } else
                tcp_close(pcb);
        }
        if (s->state == S_ERROR) {
            s->pcb = NULL;
            send_state(id, S_ERROR);
        }
        return true;
    }
    case MSG_SOCK_ACCEPT: {
        if (len < 2 || p[1] >= LINK_SOCKETS)
            return true;
        for (int i = 0; i < NPEND; i++)
            if (pend[i].used && pend[i].listener == p[0]) {
                int id = p[1];
                release(id);
                socks[id] = pend[i];
                socks[id].listener = -1;
                socks[id].credit = LINK_WINDOW;
                pend[i].used = false;
                if (socks[id].pcb)
                    tcp_arg(socks[id].pcb, &socks[id]);
                else
                    socks[id].state = S_CLOSED;
                send_state(id, socks[id].state);
                forward_rx(id);
                return true;
            }
        send_state(p[1], S_ERROR);             /* nothing waiting after all */
        return true;
    }
    case MSG_SOCK_CLOSE:
        if (len >= 1 && p[0] < LINK_SOCKETS) {
            release(p[0]);
            send_state(p[0], S_FREE);
        }
        return true;
    case MSG_SOCK_DATA:
        if (len >= 1 && p[0] < LINK_SOCKETS && socks[p[0]].used) {
            nsock_t *s = &socks[p[0]];
            size_t n = len - 1;
            if (n > (size_t)(LINK_WINDOW - s->tx_len))
                n = (size_t)(LINK_WINDOW - s->tx_len);   /* the UI kept to its window: never happens */
            memcpy(s->tx + s->tx_len, p + 1, n);
            s->tx_len = (uint16_t)(s->tx_len + n);
            flush_tx(p[0]);
        }
        return true;
    case MSG_SOCK_ACK:
        if (len >= 3 && p[0] < LINK_SOCKETS && socks[p[0]].used) {
            nsock_t *s = &socks[p[0]];
            uint16_t n = link_u16(p + 1);
            uint32_t c = (uint32_t)s->credit + n;
            s->credit = (uint16_t)(c > LINK_WINDOW ? LINK_WINDOW : c);
            uint16_t r = n < s->unacked_rx ? n : s->unacked_rx;
            if (s->pcb && r && s->state != S_LISTENING && !s->tls)
                tcp_recved(s->pcb, r);         /* open the TCP window as the app reads */
            s->unacked_rx = (uint16_t)(s->unacked_rx - r);
            forward_rx(p[0]);
        }
        return true;
    default:
        return false;
    }
}

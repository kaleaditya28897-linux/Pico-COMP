/* The link codec (common/link.h) and net.h over the link (platform/net_link.c), against a scripted
 * NET MCU that checks every frame the UI sends. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/net.h"
#include "comp/util.h"
#include "host.h"
#include "link.h"
#include "net_link.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* frames the UI sent, decoded */
static link_rx_t rx;
static struct { uint8_t type, len, p[LINK_MAX_PAYLOAD]; } sent[64];
static int nsent;

static void ui_send(const uint8_t *f, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (link_rx_byte(&rx, f[i]) && nsent < 64) {
            sent[nsent].type = rx.type;
            sent[nsent].len = rx.len;
            memcpy(sent[nsent].p, rx.buf, rx.len);
            nsent++;
        }
}

/* the NET MCU sends a frame: encode, then decode it byte by byte like the UART handler does */
static link_rx_t urx;
static void net_says(uint8_t type, const void *p, size_t n)
{
    uint8_t f[LINK_MAX_PAYLOAD + 4];
    size_t len = link_encode(f, type, p, n);
    for (size_t i = 0; i < len; i++)
        if (link_rx_byte(&urx, f[i]))
            CHECK(netlink_on_frame(urx.type, urx.buf, urx.len));
}

static int find(uint8_t type)
{
    for (int i = 0; i < nsent; i++)
        if (sent[i].type == type)
            return i;
    return -1;
}

static void codec(void)
{
    uint8_t f[300], p[LINK_MAX_PAYLOAD];
    for (int i = 0; i < LINK_MAX_PAYLOAD; i++)
        p[i] = (uint8_t)(i * 7);
    link_rx_t r = {0};
    /* noise, a frame, a corrupt frame, then a frame with SYNC bytes inside */
    uint8_t noise[] = {0x00, 0x13, 0xFF};
    for (size_t i = 0; i < sizeof noise; i++)
        CHECK(!link_rx_byte(&r, noise[i]));
    size_t n = link_encode(f, MSG_SOCK_DATA, p, LINK_MAX_PAYLOAD);
    CHECK(n == LINK_MAX_PAYLOAD + 4);
    int got = 0;
    for (size_t i = 0; i < n; i++)
        got += link_rx_byte(&r, f[i]);
    CHECK(got == 1 && r.type == MSG_SOCK_DATA && r.len == LINK_MAX_PAYLOAD && !memcmp(r.buf, p, LINK_MAX_PAYLOAD));
    n = link_encode(f, MSG_KEY, "\x03\x01\x01", 3);
    f[4] ^= 1;
    got = 0;
    for (size_t i = 0; i < n; i++)
        got += link_rx_byte(&r, f[i]);
    CHECK(got == 0 && r.bad == 1);
    uint8_t s[2] = {LINK_SYNC, LINK_SYNC};
    n = link_encode(f, MSG_SOCK_ACK, s, 2);
    got = 0;
    for (size_t i = 0; i < n; i++)
        got += link_rx_byte(&r, f[i]);
    CHECK(got == 1 && r.len == 2 && r.buf[0] == LINK_SYNC);
    n = link_encode(f, MSG_SCAN_DONE, NULL, 0);
    got = 0;
    for (size_t i = 0; i < n; i++)
        got += link_rx_byte(&r, f[i]);
    CHECK(got == 1 && r.type == MSG_SCAN_DONE && r.len == 0);
}

int main(void)
{
    host_set_fake_clock(true);
    host_init("/tmp/comp-link-test");
    codec();
    netlink_init(ui_send);

    /* no Wi-Fi yet: sockets are refused */
    CHECK(net_connect("example.org", 1965) < 0);

    /* scanning: the first call starts it */
    wifi_ap_t aps[8];
    CHECK(wifi_scan(aps, 8) == -1);
    CHECK(find(MSG_WIFI_ENABLE) >= 0 && find(MSG_WIFI_SCAN) >= 0);
    CHECK(wifi_scan(aps, 8) == -1);                          /* still busy */
    net_says(MSG_SCAN_RESULT, "\xC0\x01" "Cafe", 6);        /* -64 dBm */
    net_says(MSG_SCAN_RESULT, "\xD0\x01" "HomeNet", 9);     /* -48 */
    net_says(MSG_SCAN_RESULT, "\xB0\x01" "HomeNet", 9);     /* the same network, weaker */
    net_says(MSG_SCAN_RESULT, "\xD8\x00", 2);               /* hidden */
    net_says(MSG_SCAN_DONE, NULL, 0);
    int n = wifi_scan(aps, 8);
    CHECK(n == 2 && !strcmp(aps[0].ssid, "HomeNet") && aps[0].rssi == -48 && aps[1].rssi == -64);

    /* connecting */
    nsent = 0;
    wifi_connect("HomeNet", "secret123");
    int i = find(MSG_WIFI_CONNECT);
    CHECK(i >= 0 && sent[i].p[0] == 7 && !memcmp(sent[i].p + 1, "HomeNetsecret123", 16) && sent[i].len == 17);
    CHECK(wifi_state() == WIFI_CONNECTING);
    net_says(MSG_WIFI_STATE, "\x03\xC0\xA8\x01\x17\xD0", 6);
    CHECK(wifi_state() == WIFI_CONNECTED && !strcmp(wifi_ip(), "192.168.1.23"));

    /* a client socket */
    nsent = 0;
    int s = net_connect_tls("example.org", 1965, 2);
    CHECK(s == 0 && net_state(s) == SOCK_CONNECTING);
    i = find(MSG_SOCK_CONNECT);
    CHECK(i >= 0 && sent[i].p[0] == 0 && link_u16(sent[i].p + 1) == 1965 && sent[i].p[3] == 2 &&
          link_u32(sent[i].p + 4) == (uint32_t)sys_time() && sent[i].len == 8 + 11 && !memcmp(sent[i].p + 8, "example.org", 11));
    CHECK(net_send(s, "x", 1) == -1);                        /* not open yet */
    CHECK(!net_tls_info(s, NULL, NULL));
    {
        uint8_t m[34] = {0, 0};
        for (int k = 0; k < 32; k++)
            m[2 + k] = (uint8_t)(k * 7);
        net_says(MSG_SOCK_TLS, (const char *)m, 34);
        uint8_t v = 9, fp[32];
        CHECK(net_tls_info(s, &v, fp) && v == 0 && fp[31] == (uint8_t)(31 * 7));
    }
    net_says(MSG_SOCK_STATE, "\x00\x02", 2);
    CHECK(net_state(s) == SOCK_OPEN);

    /* sending respects the credit window and splits into chunks */
    static uint8_t big[5000];
    for (size_t k = 0; k < sizeof big; k++)
        big[k] = (uint8_t)k;
    nsent = 0;
    CHECK(net_send(s, big, sizeof big) == LINK_WINDOW);
    int chunks = 0;
    size_t bytes = 0;
    for (int k = 0; k < nsent; k++)
        if (sent[k].type == MSG_SOCK_DATA) {
            chunks++;
            bytes += sent[k].len - 1u;
            CHECK(sent[k].len - 1 <= LINK_DATA_CHUNK);
        }
    CHECK(bytes == LINK_WINDOW && chunks == (LINK_WINDOW + LINK_DATA_CHUNK - 1) / LINK_DATA_CHUNK);
    CHECK(net_send(s, big, 10) == 0);                        /* window full */
    net_says(MSG_SOCK_ACK, "\x00\x00\x02", 3);               /* 512 bytes acknowledged */
    CHECK(net_send(s, big, sizeof big) == 512);

    /* receiving: data, acknowledgements as the app reads, then the close */
    static uint8_t chunk[LINK_DATA_CHUNK + 1];
    chunk[0] = 0;
    for (int k = 0; k < LINK_DATA_CHUNK; k++)
        chunk[1 + k] = (uint8_t)('a' + k % 26);
    for (int k = 0; k < 8; k++)
        net_says(MSG_SOCK_DATA, chunk, sizeof chunk);       /* 1920 bytes, inside the window */
    char buf[4096];
    nsent = 0;
    CHECK(net_recv(s, buf, 100) == 100 && buf[0] == 'a' && buf[99] == 'a' + 99 % 26);
    CHECK(find(MSG_SOCK_ACK) < 0);                           /* small reads are acknowledged in bulk */
    CHECK(net_recv(s, buf, sizeof buf) == 1820);
    i = find(MSG_SOCK_ACK);
    CHECK(i >= 0 && link_u16(sent[i].p + 1) == 1920);
    CHECK(net_recv(s, buf, sizeof buf) == 0);
    net_says(MSG_SOCK_DATA, chunk, 11);
    net_says(MSG_SOCK_STATE, "\x00\x04", 2);                 /* closed by the server */
    CHECK(net_state(s) == SOCK_CLOSED);
    CHECK(net_recv(s, buf, sizeof buf) == 10);               /* data before the close still arrives */
    CHECK(net_recv(s, buf, sizeof buf) == -1);

    /* closing: the id is not reused until the NET MCU confirms */
    nsent = 0;
    net_close(s);
    CHECK(find(MSG_SOCK_CLOSE) >= 0);
    int s2 = net_connect("example.org", 70);
    CHECK(s2 == 1 && sent[find(MSG_SOCK_CONNECT)].p[3] == 0);
    CHECK(!*net_error(s2));
    net_says(MSG_SOCK_ERROR, "\x01Name not found", 15);
    CHECK(!strcmp(net_error(s2), "Name not found"));
    net_says(MSG_SOCK_DATA, chunk, 5);                       /* late data for the old socket 0: dropped */
    net_says(MSG_SOCK_STATE, "\x00\x00", 2);                 /* FREE */
    int s3 = net_connect("example.org", 80);
    CHECK(s3 == 0 && net_state(s3) == SOCK_CONNECTING);
    net_says(MSG_SOCK_STATE, "\x00\x02", 2);
    CHECK(net_recv(s3, buf, sizeof buf) == 0);               /* the dropped bytes did not leak in */

    /* a server: accept a waiting connection */
    nsent = 0;
    int l = net_listen(80);
    CHECK(l == 2 && net_state(l) == SOCK_LISTENING);
    CHECK(net_accept(l) == -1);
    net_says(MSG_ACCEPT_READY, "\x02", 1);
    int c = net_accept(l);
    CHECK(c == 3 && net_state(c) == SOCK_OPEN);
    i = find(MSG_SOCK_ACCEPT);
    CHECK(i >= 0 && sent[i].p[0] == 2 && sent[i].p[1] == 3);
    CHECK(net_accept(l) == -1);

    /* Wi-Fi drops: open sockets fail */
    net_says(MSG_WIFI_STATE, "\x04\x00\x00\x00\x00\x00", 6);
    CHECK(net_state(c) == SOCK_ERROR && net_state(s3) == SOCK_ERROR && net_recv(c, buf, 10) == -1);

    printf("%s (%d failures)\n", failures ? "FAIL link" : "ok link", failures);
    return failures != 0;
}

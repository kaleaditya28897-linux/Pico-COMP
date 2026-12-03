/* net.h on POSIX sockets, for the simulator. Wi-Fi is simulated: "connected" once enabled. DNS uses
 * getaddrinfo (blocking, fine on a PC); connect is non-blocking like the device's. TLS sockets run
 * core/src/tls.c here, as the NET MCU does on the device. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "comp/net.h"
#include "comp/sys.h"
#include "comp/tls.h"
#include "comp/util.h"
#include "host.h"

static struct {
    int fd;
    sock_state_t st;
    int tls_mode;
    tls_t *tls;
    void *block;
    bool handshaken, tls_info;
    uint8_t verify, fp[32];
    char err[80];
    size_t peak;
} socks[NET_MAX_SOCKETS];
static bool inited;
static wifi_state_t wstate = WIFI_OFF;

static void init(void)
{
    if (inited)
        return;
    inited = true;
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
        socks[i].fd = -1;
}

void wifi_enable(bool on)
{
    wstate = on ? WIFI_CONNECTED : WIFI_OFF;
}

wifi_state_t wifi_state(void) { return wstate; }

int wifi_scan(wifi_ap_t *out, int max)
{
    static const wifi_ap_t aps[] = {{"HomeNet", -48, true}, {"Cafe Guest", -71, false}, {"Neighbour", -83, true}};
    int n = MIN(max, COUNT(aps));
    memcpy(out, aps, sizeof aps[0] * (size_t)n);
    return n;
}

void wifi_connect(const char *ssid, const char *pass)
{
    (void)ssid;
    (void)pass;
    wstate = WIFI_CONNECTED;
}

const char *wifi_ip(void) { return wstate == WIFI_CONNECTED ? "127.0.0.1" : ""; }

/* tls.h platform hooks */
void tls_random(void *buf, size_t n) { sys_random(buf, n); }
uint32_t tls_ms(void) { return sys_ms(); }

static int slot(void)
{
    init();
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
        if (socks[i].fd < 0 && socks[i].st == SOCK_FREE)
            return i;
    return -1;
}

static void fail(int s, const char *why)
{
    socks[s].st = SOCK_ERROR;
    if (!socks[s].err[0])
        str_copy(socks[s].err, why, sizeof socks[s].err);
}

/* ---------- raw socket I/O ---------- */

static int raw_send(void *ctx, const uint8_t *buf, size_t n)
{
    int s = (int)(intptr_t)ctx;
    ssize_t w = send(socks[s].fd, buf, n, MSG_NOSIGNAL);
    if (w < 0)
        return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
    return (int)w;
}

static int raw_recv(void *ctx, uint8_t *buf, size_t n)
{
    int s = (int)(intptr_t)ctx;
    ssize_t r = recv(socks[s].fd, buf, n, 0);
    if (r == 0)
        return -1;
    if (r < 0)
        return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
    return (int)r;
}

static void tls_done(int s)
{
    if (socks[s].tls) {
        socks[s].peak = tls_peak(socks[s].tls);
        tls_free(socks[s].tls);
        socks[s].tls = NULL;
    }
    free(socks[s].block);
    socks[s].block = NULL;
}

int net_connect_tls(const char *host, int port, int tls_mode)
{
    int s = slot();
    if (s < 0 || wstate != WIFI_CONNECTED)
        return -1;
    memset(&socks[s], 0, sizeof socks[s]);
    socks[s].fd = -1;
    socks[s].tls_mode = tls_mode;
    char ps[8];
    snprintf(ps, sizeof ps, "%d", port);
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *res;   /* IPv4, like the device */
    if (getaddrinfo(host, ps, &hints, &res)) {
        fail(s, "The server's name was not found");
        return s;
    }
    int fd = socket(res->ai_family, SOCK_STREAM, 0);
    if (fd < 0) {
        freeaddrinfo(res);
        fail(s, "No socket");
        return s;
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    int r = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    socks[s].fd = fd;
    if (r && errno != EINPROGRESS) {
        fail(s, "The server refused the connection");
        return s;
    }
    socks[s].st = SOCK_CONNECTING;
    if (tls_mode != TLS_MODE_NONE) {
        socks[s].block = malloc(TLS_HEAP);
        socks[s].tls = tls_new(socks[s].block, TLS_HEAP, host, tls_mode, (uint32_t)sys_time(), raw_send, raw_recv,
                               (void *)(intptr_t)s);
        if (!socks[s].tls)
            fail(s, "Out of memory for the secure connection");
    }
    return s;
}

int net_connect(const char *host, int port) { return net_connect_tls(host, port, TLS_MODE_NONE); }

int net_listen(int port)
{
    int s = slot();
    if (s < 0)
        return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 4)) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    memset(&socks[s], 0, sizeof socks[s]);
    socks[s].fd = fd;
    socks[s].st = SOCK_LISTENING;
    return s;
}

int net_accept(int l)
{
    if (l < 0 || l >= NET_MAX_SOCKETS || socks[l].st != SOCK_LISTENING)
        return -1;
    int s = slot();
    if (s < 0)
        return -1;
    int fd = accept(socks[l].fd, NULL, NULL);
    if (fd < 0)
        return -1;
    fcntl(fd, F_SETFL, O_NONBLOCK);
    memset(&socks[s], 0, sizeof socks[s]);
    socks[s].fd = fd;
    socks[s].st = SOCK_OPEN;
    return s;
}

static void update(int s)
{
    if (socks[s].st != SOCK_CONNECTING)
        return;
    if (!socks[s].handshaken) {
        fd_set w;
        FD_ZERO(&w);
        FD_SET(socks[s].fd, &w);
        struct timeval tv = {0, 0};
        if (select(socks[s].fd + 1, NULL, &w, NULL, &tv) <= 0)
            return;
        int err = 0;
        socklen_t len = sizeof err;
        getsockopt(socks[s].fd, SOL_SOCKET, SO_ERROR, &err, &len);
        if (err) {
            fail(s, "Could not connect");
            return;
        }
        socks[s].handshaken = true;            /* TCP is up */
        if (!socks[s].tls) {
            socks[s].st = SOCK_OPEN;
            return;
        }
    }
    int r = tls_handshake(socks[s].tls);
    if (r == TLS_AGAIN)
        return;
    socks[s].tls_info = true;
    socks[s].verify = tls_verify(socks[s].tls);
    memcpy(socks[s].fp, tls_fingerprint(socks[s].tls), 32);
    if (r == TLS_FAIL) {
        fail(s, tls_error(socks[s].tls));
        tls_done(s);
        return;
    }
    socks[s].st = SOCK_OPEN;
}

sock_state_t net_state(int s)
{
    if (s < 0 || s >= NET_MAX_SOCKETS)
        return SOCK_FREE;
    update(s);
    return socks[s].st;
}

int net_send(int s, const void *buf, size_t n)
{
    sock_state_t st = net_state(s);
    if (st != SOCK_OPEN)
        return st == SOCK_CONNECTING ? 0 : -1;
    if (socks[s].tls) {
        int w = tls_write(socks[s].tls, buf, n);
        if (w == TLS_FAIL) {
            fail(s, tls_error(socks[s].tls));
            return -1;
        }
        return w;
    }
    return raw_send((void *)(intptr_t)s, buf, n);
}

int net_recv(int s, void *buf, size_t n)
{
    sock_state_t st = net_state(s);
    if (st == SOCK_CONNECTING)
        return 0;
    if (st != SOCK_OPEN)
        return -1;
    int r;
    if (socks[s].tls) {
        r = tls_read(socks[s].tls, buf, n);
        if (r == TLS_FAIL) {
            fail(s, tls_error(socks[s].tls));
            return -1;
        }
    } else
        r = raw_recv((void *)(intptr_t)s, buf, n);
    if (r < 0) {
        socks[s].st = SOCK_CLOSED;
        return -1;
    }
    return r;
}

bool net_starttls(int s, const char *host, int tls_mode)
{
    if (net_state(s) != SOCK_OPEN || socks[s].tls || tls_mode == TLS_MODE_NONE)
        return false;
    socks[s].block = malloc(TLS_HEAP);
    socks[s].tls = tls_new(socks[s].block, TLS_HEAP, host, tls_mode, (uint32_t)sys_time(), raw_send, raw_recv,
                           (void *)(intptr_t)s);
    socks[s].tls_info = false;
    if (!socks[s].tls) {
        fail(s, "Out of memory for the secure connection");
        return true;
    }
    socks[s].st = SOCK_CONNECTING;           /* update() runs the handshake (TCP is already up) */
    return true;
}

bool net_tls_info(int s, uint8_t *verify, uint8_t fp[32])
{
    if (s < 0 || s >= NET_MAX_SOCKETS || !socks[s].tls_info)
        return false;
    if (verify)
        *verify = socks[s].verify;
    if (fp)
        memcpy(fp, socks[s].fp, 32);
    return true;
}

const char *net_error(int s) { return s >= 0 && s < NET_MAX_SOCKETS ? socks[s].err : ""; }

size_t host_tls_peak(int s)
{
    if (s < 0 || s >= NET_MAX_SOCKETS)
        return 0;
    return socks[s].tls ? tls_peak(socks[s].tls) : socks[s].peak;
}

void net_close(int s)
{
    if (s < 0 || s >= NET_MAX_SOCKETS || (socks[s].fd < 0 && socks[s].st == SOCK_FREE))
        return;
    if (socks[s].tls && socks[s].st == SOCK_OPEN)
        tls_close_notify(socks[s].tls);
    tls_done(s);
    if (socks[s].fd >= 0)
        close(socks[s].fd);
    socks[s].fd = -1;
    socks[s].st = SOCK_FREE;
}

void net_poll(void) { init(); }

/* net.h on POSIX sockets, for the simulator. Wi-Fi is simulated: "connected" once enabled. DNS uses
 * getaddrinfo (blocking, fine on a PC); connect is non-blocking like the device's. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "comp/net.h"
#include "comp/util.h"

static struct {
    int fd;
    sock_state_t st;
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

static int slot(void)
{
    init();
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
        if (socks[i].fd < 0)
            return i;
    return -1;
}

int net_connect(const char *host, int port)
{
    int s = slot();
    if (s < 0 || wstate != WIFI_CONNECTED)
        return -1;
    char ps[8];
    snprintf(ps, sizeof ps, "%d", port);
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *res;   /* IPv4, like the device */
    if (getaddrinfo(host, ps, &hints, &res))
        return -1;
    int fd = socket(res->ai_family, SOCK_STREAM, 0);
    if (fd < 0) {
        freeaddrinfo(res);
        return -1;
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    int r = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (r && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    socks[s].fd = fd;
    socks[s].st = r ? SOCK_CONNECTING : SOCK_OPEN;
    return s;
}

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
    socks[s].fd = fd;
    socks[s].st = SOCK_LISTENING;
    return s;
}

int net_accept(int l)
{
    if (l < 0 || l >= NET_MAX_SOCKETS || socks[l].st != SOCK_LISTENING)
        return -1;
    int fd = accept(socks[l].fd, NULL, NULL);
    if (fd < 0)
        return -1;
    int s = slot();
    if (s < 0) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    socks[s].fd = fd;
    socks[s].st = SOCK_OPEN;
    return s;
}

static void update(int s)
{
    if (socks[s].st != SOCK_CONNECTING)
        return;
    fd_set w;
    FD_ZERO(&w);
    FD_SET(socks[s].fd, &w);
    struct timeval tv = {0, 0};
    if (select(socks[s].fd + 1, NULL, &w, NULL, &tv) > 0) {
        int err = 0;
        socklen_t len = sizeof err;
        getsockopt(socks[s].fd, SOL_SOCKET, SO_ERROR, &err, &len);
        socks[s].st = err ? SOCK_ERROR : SOCK_OPEN;
    }
}

sock_state_t net_state(int s)
{
    if (s < 0 || s >= NET_MAX_SOCKETS || socks[s].fd < 0)
        return SOCK_FREE;
    update(s);
    return socks[s].st;
}

int net_send(int s, const void *buf, size_t n)
{
    if (net_state(s) != SOCK_OPEN)
        return net_state(s) == SOCK_CONNECTING ? 0 : -1;
    ssize_t w = send(socks[s].fd, buf, n, MSG_NOSIGNAL);
    if (w < 0)
        return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
    return (int)w;
}

int net_recv(int s, void *buf, size_t n)
{
    sock_state_t st = net_state(s);
    if (st == SOCK_CONNECTING)
        return 0;
    if (st != SOCK_OPEN)
        return -1;
    ssize_t r = recv(socks[s].fd, buf, n, 0);
    if (r == 0) {
        socks[s].st = SOCK_CLOSED;
        return -1;
    }
    if (r < 0)
        return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
    return (int)r;
}

void net_close(int s)
{
    if (s < 0 || s >= NET_MAX_SOCKETS || socks[s].fd < 0)
        return;
    close(socks[s].fd);
    socks[s].fd = -1;
    socks[s].st = SOCK_FREE;
}

void net_poll(void) { init(); }

/* Streams over net.h (see stream.h). */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "comp/mem.h"
#include "comp/net.h"
#include "comp/stream.h"
#include "comp/sys.h"
#include "comp/tls.h"
#include "comp/util.h"
#include "comp/vfs.h"

struct stream {
    int sock;
    stream_state_t st;
    tls_mode_t tls;
    bool eof, wait_wifi;
    uint32_t wait_since;
    char host[96];
    int port;
    char err[96];
    uint8_t in[STREAM_INBUF];
    int in_len;
    uint8_t out[STREAM_OUTBUF];
    int out_len;
};

_Static_assert(sizeof(struct stream) <= STREAM_SIZE, "STREAM_SIZE");

/* ---------- trust on first use ---------- */

#define KNOWN_HOSTS HOME "/.known_hosts"

/* 1 = known and matches, 0 = new (now stored), -1 = differs */
static int tofu_check(const char *host, int port, const uint8_t fpb[32])
{
    char fp[65], key[120], line[200];
    for (int i = 0; i < 32; i++)
        snprintf(fp + 2 * i, 3, "%02x", fpb[i]);
    snprintf(key, sizeof key, "%s:%d ", host, port);
    vfile_t *f = vf_open(KNOWN_HOSTS, "r");
    if (f) {
        while (vf_gets(f, line, sizeof line) >= 0)
            if (str_starts(line, key)) {
                vf_close(f);
                return !strcmp(line + strlen(key), fp) ? 1 : -1;
            }
        vf_close(f);
    }
    f = vf_open(KNOWN_HOSTS, "a");
    if (f) {
        vf_printf(f, "%s%s\n", key, fp);
        vf_close(f);
    }
    return 0;
}

void tofu_forget(const char *host, int port)
{
    char key[120], line[200];
    snprintf(key, sizeof key, "%s:%d ", host, port);
    vfile_t *in = vf_open(KNOWN_HOSTS, "r");
    if (!in)
        return;
    vfile_t *out = vfs_create(KNOWN_HOSTS);
    bool ok = out != NULL;
    while (ok && vf_gets(in, line, sizeof line) >= 0)
        if (!str_starts(line, key))
            ok = vf_printf(out, "%s\n", line) >= 0;
    vf_close(in);
    if (out)
        vfs_commit(out, KNOWN_HOSTS, ok);
}

/* ---------- streams ---------- */

void stream_init(stream_t *s)
{
    memset(s, 0, sizeof *s);
    s->sock = -1;
    s->st = STREAM_CLOSED;
}

stream_t *stream_alloc(void)
{
    stream_t *s = app_mem(sizeof *s);
    stream_init(s);
    return s;
}

static void fail(stream_t *s, const char *why)
{
    if (s->st != STREAM_ERROR)
        str_copy(s->err, why && *why ? why : "The connection failed", sizeof s->err);
    s->st = STREAM_ERROR;
}

void stream_close(stream_t *s)
{
    if (!s)
        return;
    if (s->sock >= 0)
        net_close(s->sock);
    s->sock = -1;
    s->wait_wifi = false;
    if (s->st == STREAM_OPEN || s->st == STREAM_CONNECTING)
        s->st = STREAM_CLOSED;
}

static bool open_socket(stream_t *s)
{
    s->wait_wifi = false;
    s->sock = net_connect_tls(s->host, s->port, (int)s->tls);
    if (s->sock < 0) {
        fail(s, "Too many connections open");
        return false;
    }
    return true;
}

bool stream_connect(stream_t *s, const char *host, int port, tls_mode_t tls)
{
    stream_close(s);
    s->st = STREAM_CONNECTING;
    s->err[0] = 0;
    s->in_len = s->out_len = 0;
    s->eof = false;
    s->tls = tls;
    str_copy(s->host, host, sizeof s->host);
    s->port = port;
    s->wait_since = sys_ms();
    if (wifi_state() != WIFI_CONNECTED) {
        if (!*cfg_get("wifi_ssid", "")) {
            fail(s, "Wi-Fi is not set up yet (Settings, Wi-Fi network)");
            return false;
        }
        if (wifi_state() == WIFI_OFF || wifi_state() == WIFI_FAILED)
            wifi_enable(true);
        s->wait_wifi = true;                   /* stream_poll connects once Wi-Fi is up */
        return true;
    }
    return open_socket(s);
}

static void check_tls(stream_t *s)
{
    if (s->tls != TLS_TOFU)
        return;
    uint8_t fp[32];
    if (!net_tls_info(s->sock, NULL, fp)) {
        fail(s, "No certificate");
        return;
    }
    if (tofu_check(s->host, s->port, fp) < 0)
        fail(s, "This server's certificate has changed since the first visit");
}

static void pump(stream_t *s)
{
    if (s->out_len) {
        int w = net_send(s->sock, s->out, (size_t)s->out_len);
        if (w < 0) {
            fail(s, *net_error(s->sock) ? net_error(s->sock) : "Connection lost while sending");
            return;
        }
        memmove(s->out, s->out + w, (size_t)(s->out_len - w));
        s->out_len -= w;
    }
    while (!s->eof && s->in_len < STREAM_INBUF) {
        int r = net_recv(s->sock, s->in + s->in_len, (size_t)(STREAM_INBUF - s->in_len));
        if (r < 0) {
            if (net_state(s->sock) == SOCK_ERROR && *net_error(s->sock))
                fail(s, net_error(s->sock));
            s->eof = true;
            break;
        }
        if (!r)
            break;
        s->in_len += r;
    }
}

void stream_poll(stream_t *s)
{
    if (!s)
        return;
    if (s->wait_wifi && s->st == STREAM_CONNECTING) {
        wifi_state_t w = wifi_state();
        if (w == WIFI_CONNECTED) {
            open_socket(s);
            s->wait_since = sys_ms();
        }
        else if (w == WIFI_FAILED || sys_ms() - s->wait_since > 30000) {
            s->wait_wifi = false;
            fail(s, w == WIFI_FAILED ? "Could not join the Wi-Fi network" : "Wi-Fi did not connect in time");
        }
    }
    if (s->sock < 0 || s->st == STREAM_ERROR)
        return;
    if (s->st == STREAM_CONNECTING) {
        sock_state_t ns = net_state(s->sock);
        if (ns == SOCK_OPEN) {
            s->st = STREAM_OPEN;
            check_tls(s);
        } else if (ns == SOCK_ERROR || ns == SOCK_CLOSED || ns == SOCK_FREE) {
            const char *e = net_error(s->sock);
            fail(s, *e ? e : ns == SOCK_CLOSED ? "The server closed the connection" : "Could not connect");
        } else if (sys_ms() - s->wait_since > 30000) {
            fail(s, "The server did not answer");
            net_close(s->sock);
            s->sock = -1;
        }
    }
    if (s->st == STREAM_OPEN)
        pump(s);
}

bool stream_starttls(stream_t *s, tls_mode_t tls)
{
    if (!s || s->st != STREAM_OPEN || tls == TLS_NONE)
        return false;
    s->in_len = 0;
    s->tls = tls;
    if (!net_starttls(s->sock, s->host, (int)tls)) {
        fail(s, "The secure connection could not start");
        return false;
    }
    s->st = STREAM_CONNECTING;
    s->wait_since = sys_ms();
    return true;
}

stream_state_t stream_state(const stream_t *s)
{
    if (!s)
        return STREAM_ERROR;
    if (s->st == STREAM_OPEN && s->eof && !s->in_len)
        return STREAM_CLOSED;
    return s->st;
}

const char *stream_error(const stream_t *s) { return s && s->err[0] ? s->err : "Connection closed"; }
bool stream_idle(const stream_t *s) { return !s || !s->out_len; }
int stream_socket(const stream_t *s) { return s ? s->sock : -1; }

int stream_write(stream_t *s, const void *data, size_t n)
{
    if (!s || (s->st != STREAM_OPEN && s->st != STREAM_CONNECTING) || n > (size_t)(STREAM_OUTBUF - s->out_len))
        return -1;
    memcpy(s->out + s->out_len, data, n);
    s->out_len += (int)n;
    return (int)n;
}

int stream_printf(stream_t *s, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof buf)
        return -1;
    return stream_write(s, buf, (size_t)n);
}

int stream_read(stream_t *s, void *buf, size_t n)
{
    if (!s)
        return -1;
    if (!s->in_len)
        return s->eof || s->st == STREAM_ERROR || s->st == STREAM_CLOSED ? -1 : 0;
    size_t k = MIN(n, (size_t)s->in_len);
    memcpy(buf, s->in, k);
    memmove(s->in, s->in + k, (size_t)s->in_len - k);
    s->in_len -= (int)k;
    return (int)k;
}

int stream_gets(stream_t *s, char *line, int max)
{
    if (!s || !s->in_len)
        return -1;
    uint8_t *nl = memchr(s->in, '\n', (size_t)s->in_len);
    int take;
    if (nl)
        take = (int)(nl - s->in) + 1;
    else if (s->in_len == STREAM_INBUF || s->eof)
        take = s->in_len;                      /* an over-long line, or the last one */
    else
        return -1;
    int n = take;
    if (n && s->in[n - 1] == '\n')
        n--;
    if (n && s->in[n - 1] == '\r')
        n--;
    if (n > max - 1)
        n = max - 1;
    memcpy(line, s->in, (size_t)n);
    line[n] = 0;
    memmove(s->in, s->in + take, (size_t)(s->in_len - take));
    s->in_len -= take;
    return n;
}

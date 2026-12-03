/* Streams over net.h, plain or TLS (see stream.h). */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "comp/cabundle.h"
#include "comp/heap.h"
#include "comp/mem.h"
#include "comp/net.h"
#include "comp/stream.h"
#include "comp/sys.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "mbedtls/platform.h"
#include "mbedtls/platform_time.h"
#include "mbedtls/sha256.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#define INBUF 4096
#define OUTBUF 4096
#define MAX_TLS 4

struct stream {
    int sock;
    stream_state_t st;
    tls_mode_t tls;
    bool tls_capable, handshaking, eof, tls_ready, wait_wifi;
    uint32_t wait_since;
    char host[96];
    int port;
    char err[96];
    void *heap_block;
    heap_t *heap;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    uint8_t in[INBUF];
    int in_len;
    uint8_t out[OUTBUF];
    int out_len;
};

/* ---------- mbedTLS glue: memory, time, randomness ---------- */

static heap_t *heaps[MAX_TLS];
static heap_t *cur_heap;

static void *tls_calloc(size_t n, size_t size) { return heap_calloc(cur_heap, n, size); }

static void tls_free(void *p)
{
    if (!p)
        return;
    for (int i = 0; i < MAX_TLS; i++)
        if (heaps[i])
            heap_free(heaps[i], p);           /* ignored by the heaps that do not own it */
}

static mbedtls_time_t tls_time(mbedtls_time_t *t)
{
    mbedtls_time_t now = (mbedtls_time_t)sys_time();
    if (t)
        *t = now;
    return now;
}

struct tm *mbedtls_platform_gmtime_r(const mbedtls_time_t *tt, struct tm *tm)
{
    long long days = *tt / 86400, rem = *tt % 86400;
    if (rem < 0) {
        rem += 86400;
        days--;
    }
    /* civil from days (H. Hinnant) */
    long long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = (long long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp < 10 ? mp + 3 : mp - 9;
    memset(tm, 0, sizeof *tm);
    tm->tm_year = (int)(y + (m <= 2) - 1900);
    tm->tm_mon = (int)m - 1;
    tm->tm_mday = (int)d;
    tm->tm_hour = (int)(rem / 3600);
    tm->tm_min = (int)(rem / 60 % 60);
    tm->tm_sec = (int)(rem % 60);
    return tm;
}

mbedtls_ms_time_t mbedtls_ms_time(void) { return (mbedtls_ms_time_t)sys_ms(); }

static int tls_rng(void *ctx, unsigned char *out, size_t n)
{
    (void)ctx;
    sys_random(out, n);
    return 0;
}

static void glue_once(void)
{
    static bool done;
    if (done)
        return;
    done = true;
    mbedtls_platform_set_calloc_free(tls_calloc, tls_free);
    mbedtls_platform_set_time(tls_time);
}

/* ---------- trusted roots: looked up by the issuer of the certificate being checked ---------- */

static const unsigned char *extra_der;
static size_t extra_len;

void stream_trust_der(const unsigned char *der, size_t len)
{
    extra_der = der;
    extra_len = len;
}

static int ca_lookup(void *ctx, mbedtls_x509_crt const *child, mbedtls_x509_crt **cands)
{
    (void)ctx;
    mbedtls_x509_crt *chain = NULL;
    for (int i = -1; i < ca_bundle_count; i++) {
        const unsigned char *der = i < 0 ? extra_der : ca_bundle[i].der;
        size_t len = i < 0 ? extra_len : ca_bundle[i].len;
        if (!der)
            continue;
        if (i >= 0 && (ca_bundle[i].subject_len != child->issuer_raw.len ||
                       memcmp(der + ca_bundle[i].subject_off, child->issuer_raw.p, child->issuer_raw.len)))
            continue;
        if (!chain) {
            chain = mbedtls_calloc(1, sizeof *chain);
            if (!chain)
                break;
            mbedtls_x509_crt_init(chain);
        }
        mbedtls_x509_crt_parse_der_nocopy(chain, der, len);   /* a bad entry is skipped */
    }
    if (chain && !chain->raw.p) {               /* nothing parsed */
        mbedtls_x509_crt_free(chain);
        mbedtls_free(chain);
        chain = NULL;
    }
    *cands = chain;
    return 0;
}

/* ---------- trust on first use ---------- */

#define KNOWN_HOSTS HOME "/.known_hosts"

static void fingerprint(const mbedtls_x509_crt *c, char out[65])
{
    unsigned char h[32];
    mbedtls_sha256(c->raw.p, c->raw.len, h, 0);
    for (int i = 0; i < 32; i++)
        snprintf(out + 2 * i, 3, "%02x", h[i]);
}

/* 1 = known and matches, 0 = new (now stored), -1 = differs */
static int tofu_check(const char *host, int port, const char *fp)
{
    char key[120], line[200];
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

/* ---------- BIO: mbedTLS reads and writes the socket ---------- */

static int bio_send(void *ctx, const unsigned char *buf, size_t n)
{
    stream_t *s = ctx;
    int w = net_send(s->sock, buf, n);
    if (w < 0)
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return w ? w : MBEDTLS_ERR_SSL_WANT_WRITE;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t n)
{
    stream_t *s = ctx;
    int r = net_recv(s->sock, buf, n);
    if (r < 0)
        return 0;                              /* EOF */
    return r ? r : MBEDTLS_ERR_SSL_WANT_READ;
}

/* ---------- streams ---------- */

stream_t *stream_alloc(bool tls_capable)
{
    stream_t *s = app_mem(sizeof *s);
    s->sock = -1;
    s->st = STREAM_CLOSED;
    s->tls_capable = tls_capable;
    if (tls_capable)
        s->heap_block = app_mem(STREAM_TLS_HEAP);
    return s;
}

static void fail(stream_t *s, const char *why)
{
    if (s->st != STREAM_ERROR)
        str_copy(s->err, why, sizeof s->err);
    s->st = STREAM_ERROR;
}

static void tls_teardown(stream_t *s)
{
    if (!s->tls_ready)
        return;
    cur_heap = s->heap;
    mbedtls_ssl_free(&s->ssl);
    mbedtls_ssl_config_free(&s->conf);
    for (int i = 0; i < MAX_TLS; i++)
        if (heaps[i] == s->heap)
            heaps[i] = NULL;
    s->tls_ready = false;
}

void stream_close(stream_t *s)
{
    if (!s)
        return;
    if (s->tls_ready && s->st == STREAM_OPEN) {
        cur_heap = s->heap;
        mbedtls_ssl_close_notify(&s->ssl);
    }
    tls_teardown(s);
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
    s->sock = net_connect(s->host, s->port);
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
    s->tls = s->tls_capable ? tls : TLS_NONE;
    s->handshaking = s->tls != TLS_NONE;
    str_copy(s->host, host, sizeof s->host);
    s->port = port;
    if (tls != TLS_NONE && !s->tls_capable) {
        fail(s, "TLS is not available here");
        return false;
    }
    if (wifi_state() != WIFI_CONNECTED) {
        if (!*cfg_get("wifi_ssid", "")) {
            fail(s, "Wi-Fi is not set up yet (Settings, Wi-Fi network)");
            return false;
        }
        if (wifi_state() == WIFI_OFF || wifi_state() == WIFI_FAILED)
            wifi_enable(true);
        s->wait_wifi = true;                   /* stream_poll connects once Wi-Fi is up */
        s->wait_since = sys_ms();
    } else if (!open_socket(s))
        return false;
    if (s->tls == TLS_NONE)
        return true;
    glue_once();
    s->heap = heap_init(s->heap_block, STREAM_TLS_HEAP);
    for (int i = 0; i < MAX_TLS; i++)
        if (!heaps[i]) {
            heaps[i] = s->heap;
            break;
        }
    cur_heap = s->heap;
    mbedtls_ssl_init(&s->ssl);
    mbedtls_ssl_config_init(&s->conf);
    s->tls_ready = true;
    if (mbedtls_ssl_config_defaults(&s->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        fail(s, "TLS set-up failed");
        return false;
    }
    mbedtls_ssl_conf_rng(&s->conf, tls_rng, NULL);
    if (s->tls == TLS_VERIFY) {
        mbedtls_ssl_conf_authmode(&s->conf, MBEDTLS_SSL_VERIFY_OPTIONAL);   /* checked after the handshake */
        mbedtls_ssl_conf_ca_cb(&s->conf, ca_lookup, NULL);
    } else
        mbedtls_ssl_conf_authmode(&s->conf, MBEDTLS_SSL_VERIFY_NONE);
    if (mbedtls_ssl_setup(&s->ssl, &s->conf) != 0 || mbedtls_ssl_set_hostname(&s->ssl, host) != 0) {
        fail(s, "Out of memory for TLS");
        return false;
    }
    mbedtls_ssl_set_bio(&s->ssl, s, bio_send, bio_recv, NULL);
    return true;
}

static void finish_handshake(stream_t *s)
{
    const mbedtls_x509_crt *peer = mbedtls_ssl_get_peer_cert(&s->ssl);
    if (s->tls == TLS_VERIFY) {
        uint32_t flags = mbedtls_ssl_get_verify_result(&s->ssl);
        if (!sys_time())                       /* clock never set: dates cannot be judged */
            flags &= ~(uint32_t)(MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE);
        if (flags) {
            fail(s, flags & MBEDTLS_X509_BADCERT_CN_MISMATCH ? "The certificate is for a different name"
                  : flags & (MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE) ? "The certificate has expired"
                  : flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED ? "The certificate is not from a trusted authority"
                                                             : "The certificate is not valid");
            return;
        }
    } else if (s->tls == TLS_TOFU) {
        if (!peer) {
            fail(s, "No certificate");
            return;
        }
        char fp[65];
        fingerprint(peer, fp);
        if (tofu_check(s->host, s->port, fp) < 0) {
            fail(s, "This server's certificate has changed since the first visit");
            return;
        }
    }
    s->handshaking = false;
    s->st = STREAM_OPEN;
}

static void pump(stream_t *s)
{
    /* send what is queued */
    if (s->out_len) {
        int w;
        if (s->tls != TLS_NONE) {
            cur_heap = s->heap;
            w = mbedtls_ssl_write(&s->ssl, s->out, (size_t)s->out_len);
            if (w == MBEDTLS_ERR_SSL_WANT_WRITE || w == MBEDTLS_ERR_SSL_WANT_READ)
                w = 0;
        } else
            w = net_send(s->sock, s->out, (size_t)s->out_len);
        if (w < 0) {
            fail(s, "Connection lost while sending");
            return;
        }
        memmove(s->out, s->out + w, (size_t)(s->out_len - w));
        s->out_len -= w;
    }
    /* receive into the inbox */
    while (!s->eof && s->in_len < INBUF) {
        int r;
        if (s->tls != TLS_NONE) {
            cur_heap = s->heap;
            r = mbedtls_ssl_read(&s->ssl, s->in + s->in_len, (size_t)(INBUF - s->in_len));
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
                break;
            if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
                s->eof = true;
                break;
            }
            if (r < 0) {
                fail(s, "The secure connection failed");
                return;
            }
        } else {
            r = net_recv(s->sock, s->in + s->in_len, (size_t)(INBUF - s->in_len));
            if (r < 0) {
                s->eof = true;
                break;
            }
            if (r == 0)
                break;
        }
        s->in_len += r;
    }
}

void stream_poll(stream_t *s)
{
    if (s && s->wait_wifi && s->st == STREAM_CONNECTING) {
        wifi_state_t w = wifi_state();
        if (w == WIFI_CONNECTED)
            open_socket(s);
        else if (w == WIFI_FAILED || sys_ms() - s->wait_since > 30000) {
            s->wait_wifi = false;
            fail(s, w == WIFI_FAILED ? "Could not join the Wi-Fi network" : "Wi-Fi did not connect in time");
        }
    }
    if (!s || s->sock < 0 || s->st == STREAM_ERROR)
        return;
    sock_state_t ns = net_state(s->sock);
    if (s->st == STREAM_CONNECTING && !s->handshaking) {
        if (ns == SOCK_OPEN)
            s->st = STREAM_OPEN;
        else if (ns == SOCK_ERROR || ns == SOCK_CLOSED) {
            fail(s, "Could not connect");
            return;
        }
    }
    if (s->handshaking) {
        if (ns == SOCK_CONNECTING)
            return;
        if (ns == SOCK_ERROR) {
            fail(s, "Could not connect");
            return;
        }
        cur_heap = s->heap;
        int r = mbedtls_ssl_handshake(&s->ssl);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (ns == SOCK_CLOSED)
                fail(s, "The server closed the connection");
            return;
        }
        if (r != 0) {
            char m[64];
            snprintf(m, sizeof m, "Secure connection refused (-0x%04x)", (unsigned)-r);
            fail(s, m);
            return;
        }
        finish_handshake(s);
        if (s->st != STREAM_OPEN)
            return;
    }
    if (s->st == STREAM_OPEN)
        pump(s);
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

int stream_write(stream_t *s, const void *data, size_t n)
{
    if (!s || (s->st != STREAM_OPEN && s->st != STREAM_CONNECTING) || n > (size_t)(OUTBUF - s->out_len))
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
    else if (s->in_len == INBUF || s->eof)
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

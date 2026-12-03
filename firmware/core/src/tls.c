/* TLS client sessions over caller-supplied I/O (see tls.h). */
#include <stdio.h>
#include <string.h>

#include "comp/cabundle.h"
#include "comp/heap.h"
#include "comp/tls.h"
#include "mbedtls/platform.h"
#include "mbedtls/platform_time.h"
#include "mbedtls/sha256.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#define MAX_SESSIONS 8

struct tls_session {
    heap_t *heap;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    int mode;
    bool clock_known;
    uint8_t verify;
    uint8_t fp[32];
    char err[64];
    tls_send_fn send;
    tls_recv_fn recv;
    void *ctx;
    size_t wpend;              /* a write that returned TLS_AGAIN: retried with exactly this length */
};

/* ---------- mbedTLS glue: memory, time, randomness ---------- */

static heap_t *heaps[MAX_SESSIONS];
static heap_t *cur_heap;

static void *tls_calloc(size_t n, size_t size) { return cur_heap ? heap_calloc(cur_heap, n, size) : NULL; }

static void tls_freefn(void *p)
{
    if (!p)
        return;
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (heaps[i])
            heap_free(heaps[i], p);           /* ignored by the heaps that do not own it */
}

static uint32_t clock_base, clock_base_ms;

static mbedtls_time_t tls_time(mbedtls_time_t *t)
{
    mbedtls_time_t now = clock_base ? (mbedtls_time_t)(clock_base + (tls_ms() - clock_base_ms) / 1000) : 0;
    if (t)
        *t = now;
    return now;
}

mbedtls_ms_time_t mbedtls_ms_time(void) { return (mbedtls_ms_time_t)tls_ms(); }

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

static int rng(void *ctx, unsigned char *out, size_t n)
{
    (void)ctx;
    tls_random(out, n);
    return 0;
}

static void glue_once(void)
{
    static bool done;
    if (done)
        return;
    done = true;
    mbedtls_platform_set_calloc_free(tls_calloc, tls_freefn);
    mbedtls_platform_set_time(tls_time);
}

/* ---------- trusted roots: looked up by the issuer of the certificate being checked ---------- */

static const uint8_t *extra_der;
static size_t extra_len;

void tls_trust_der(const uint8_t *der, size_t len)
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

/* ---------- I/O ---------- */

static int bio_send(void *ctx, const unsigned char *buf, size_t n)
{
    tls_t *t = ctx;
    int w = t->send(t->ctx, buf, n);
    if (w < 0)
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return w ? w : MBEDTLS_ERR_SSL_WANT_WRITE;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t n)
{
    tls_t *t = ctx;
    int r = t->recv(t->ctx, buf, n);
    if (r < 0)
        return 0;                              /* EOF */
    return r ? r : MBEDTLS_ERR_SSL_WANT_READ;
}

/* ---------- sessions ---------- */

tls_t *tls_new(void *block, size_t size, const char *host, int mode, uint32_t now,
               tls_send_fn send, tls_recv_fn recv, void *ctx)
{
    glue_once();
    if (now) {
        clock_base = now;
        clock_base_ms = tls_ms();
    }
    heap_t *h = heap_init(block, size);
    if (!h)
        return NULL;
    int slot = -1;
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (!heaps[i]) {
            slot = i;
            break;
        }
    if (slot < 0)
        return NULL;
    cur_heap = h;
    tls_t *t = heap_calloc(h, 1, sizeof *t);
    if (!t)
        return NULL;
    heaps[slot] = h;
    t->heap = h;
    t->mode = mode;
    t->clock_known = clock_base != 0;
    t->send = send;
    t->recv = recv;
    t->ctx = ctx;
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
    if (mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0)
        goto fail;
    mbedtls_ssl_conf_rng(&t->conf, rng, NULL);
    if (mode == TLS_MODE_VERIFY) {
        mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_OPTIONAL);   /* judged after the handshake */
        mbedtls_ssl_conf_ca_cb(&t->conf, ca_lookup, NULL);
    } else
        mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_NONE);
    if (mbedtls_ssl_setup(&t->ssl, &t->conf) != 0 || mbedtls_ssl_set_hostname(&t->ssl, host) != 0)
        goto fail;
    mbedtls_ssl_set_bio(&t->ssl, t, bio_send, bio_recv, NULL);
    return t;
fail:
    tls_free(t);
    return NULL;
}

void tls_free(tls_t *t)
{
    if (!t)
        return;
    cur_heap = t->heap;
    heap_t *h = t->heap;
    mbedtls_ssl_free(&t->ssl);
    mbedtls_ssl_config_free(&t->conf);
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (heaps[i] == h)
            heaps[i] = NULL;
    cur_heap = NULL;
}

int tls_handshake(tls_t *t)
{
    cur_heap = t->heap;
    int r = mbedtls_ssl_handshake(&t->ssl);
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
        return TLS_AGAIN;
    if (r != 0) {
        if (r == MBEDTLS_ERR_SSL_ALLOC_FAILED)
            snprintf(t->err, sizeof t->err, "Out of memory for the secure connection");
        else if (r == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE)
            snprintf(t->err, sizeof t->err, "The server refused the secure connection");
        else
            snprintf(t->err, sizeof t->err, "Secure connection failed (-0x%04x)", -r);
        return TLS_FAIL;
    }
    const mbedtls_x509_crt *peer = mbedtls_ssl_get_peer_cert(&t->ssl);
    if (peer)
        mbedtls_sha256(peer->raw.p, peer->raw.len, t->fp, 0);
    if (t->mode == TLS_MODE_VERIFY) {
        uint32_t f = mbedtls_ssl_get_verify_result(&t->ssl);
        uint8_t v = 0;
        if (f & MBEDTLS_X509_BADCERT_EXPIRED)
            v |= TLSV_EXPIRED;
        if (f & MBEDTLS_X509_BADCERT_FUTURE)
            v |= TLSV_FUTURE;
        if (f & MBEDTLS_X509_BADCERT_NOT_TRUSTED)
            v |= TLSV_NOT_TRUSTED;
        if (f & MBEDTLS_X509_BADCERT_CN_MISMATCH)
            v |= TLSV_NAME;
        if (f & ~(uint32_t)(MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE |
                            MBEDTLS_X509_BADCERT_NOT_TRUSTED | MBEDTLS_X509_BADCERT_CN_MISMATCH))
            v |= TLSV_OTHER;
        if (!t->clock_known)                   /* dates cannot be judged without a clock */
            v &= (uint8_t)~(TLSV_EXPIRED | TLSV_FUTURE);
        if (!peer)
            v |= TLSV_OTHER;
        t->verify = v;
        if (v) {
            snprintf(t->err, sizeof t->err, "%s",
                     v & TLSV_NAME ? "The certificate is for a different name"
                     : v & (TLSV_EXPIRED | TLSV_FUTURE) ? "The certificate has expired"
                     : v & TLSV_NOT_TRUSTED ? "The certificate is not from a trusted authority"
                                            : "The certificate is not valid");
            return TLS_FAIL;
        }
    }
    return 1;
}

int tls_read(tls_t *t, uint8_t *buf, size_t n)
{
    cur_heap = t->heap;
    int r = mbedtls_ssl_read(&t->ssl, buf, n);
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
        return TLS_AGAIN;
    if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
        return TLS_EOF;
    if (r < 0) {
        snprintf(t->err, sizeof t->err, "The secure connection failed (-0x%04x)", -r);
        return TLS_FAIL;
    }
    return r;
}

int tls_write(tls_t *t, const uint8_t *buf, size_t n)
{
    /* mbedTLS wants a retry with the same arguments, and then reports the length it is given: the
     * caller keeps its unsent bytes at the front of its buffer, so retrying with the same length is
     * the same data even if more was queued behind it */
    if (t->wpend)
        n = t->wpend;
    else {
        int max = mbedtls_ssl_get_max_out_record_payload(&t->ssl);
        if (max > 0 && n > (size_t)max)
            n = (size_t)max;
    }
    if (!n)
        return 0;
    cur_heap = t->heap;
    int w = mbedtls_ssl_write(&t->ssl, buf, n);
    if (w == MBEDTLS_ERR_SSL_WANT_WRITE || w == MBEDTLS_ERR_SSL_WANT_READ) {
        t->wpend = n;
        return TLS_AGAIN;
    }
    t->wpend = 0;
    if (w < 0) {
        snprintf(t->err, sizeof t->err, "The secure connection failed (-0x%04x)", -w);
        return TLS_FAIL;
    }
    return w;
}

bool tls_pending(tls_t *t) { return mbedtls_ssl_get_bytes_avail(&t->ssl) > 0; }

void tls_close_notify(tls_t *t)
{
    cur_heap = t->heap;
    mbedtls_ssl_close_notify(&t->ssl);
}

uint8_t tls_verify(const tls_t *t) { return t->verify; }
const uint8_t *tls_fingerprint(const tls_t *t) { return t->fp; }
const char *tls_error(const tls_t *t) { return t->err[0] ? t->err : "The secure connection failed"; }
size_t tls_peak(const tls_t *t) { return heap_peak(t->heap); }

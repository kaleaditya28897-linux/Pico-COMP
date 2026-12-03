/* TLS 1.2 client sessions (mbedTLS), independent of the socket layer: the caller moves ciphertext
 * through two callbacks and gives each session a memory block. On the device this runs on the NET
 * MCU under its lwIP sockets (net/wifi.c); in the simulator under the POSIX sockets
 * (host/net_posix.c). Apps never see it: they ask net.h for a TLS connection.
 *
 * Certificates are checked against the Mozilla roots in cabundle.c (parsed only when a chain names
 * them), the host name, and the dates (skipped while the clock is unknown). In TOFU mode nothing is
 * checked here; the caller compares the SHA-256 fingerprint with what it saw before. */
#ifndef COMP_TLS_H
#define COMP_TLS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TLS_HEAP (60 * 1024)   /* per session; real servers peak at 37-52 KB (2026 measurement) */

enum { TLS_MODE_NONE, TLS_MODE_VERIFY, TLS_MODE_TOFU };

/* verify result bits reported to the UI (a stable subset of mbedTLS's) */
#define TLSV_EXPIRED 0x01
#define TLSV_NOT_TRUSTED 0x02
#define TLSV_NAME 0x04
#define TLSV_OTHER 0x08
#define TLSV_FUTURE 0x10

/* return values of tls_step / tls_read / tls_write besides byte counts */
#define TLS_AGAIN 0            /* nothing to do until more ciphertext arrives or can be sent */
#define TLS_EOF (-1)           /* the peer closed */
#define TLS_FAIL (-2)

typedef struct tls_session tls_t;

/* bio: send returns bytes taken (0 = try later, <0 = broken); recv returns bytes (0 = none yet,
 * <0 = the connection closed) */
typedef int (*tls_send_fn)(void *ctx, const uint8_t *buf, size_t n);
typedef int (*tls_recv_fn)(void *ctx, uint8_t *buf, size_t n);

/* block: TLS_HEAP bytes the session owns until tls_free(); now: unix time or 0 if unknown */
tls_t *tls_new(void *block, size_t size, const char *host, int mode, uint32_t now,
               tls_send_fn send, tls_recv_fn recv, void *ctx);
int tls_handshake(tls_t *t);   /* 1 done, TLS_AGAIN, TLS_FAIL (then tls_error / tls_verify) */
int tls_read(tls_t *t, uint8_t *buf, size_t n);
int tls_write(tls_t *t, const uint8_t *buf, size_t n);
bool tls_pending(tls_t *t);    /* decrypted bytes are buffered inside */
void tls_close_notify(tls_t *t);
void tls_free(tls_t *t);

uint8_t tls_verify(const tls_t *t);              /* TLSV_* bits found (VERIFY mode) */
const uint8_t *tls_fingerprint(const tls_t *t);  /* SHA-256 of the server's certificate (32 bytes) */
const char *tls_error(const tls_t *t);
size_t tls_peak(const tls_t *t);                 /* most heap bytes used */

void tls_trust_der(const uint8_t *der, size_t len);   /* one extra root (tests) */

/* supplied by the platform */
void tls_random(void *buf, size_t n);
uint32_t tls_ms(void);

#endif
